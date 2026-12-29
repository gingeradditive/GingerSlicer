#ifndef slic3r_ExtrusionProcessor_hpp_
#define slic3r_ExtrusionProcessor_hpp_

// This algorithm is copied from PrusaSlicer, original author is Pavel Mikus(pavel.mikus.mail@seznam.cz)

#include "../AABBTreeLines.hpp"
//#include "../SupportSpotsGenerator.hpp"
#include "../libslic3r.h"
#include "../ExtrusionEntity.hpp"
#include "../Layer.hpp"
#include "../Point.hpp"
#include "../SVG.hpp"
#include "../BoundingBox.hpp"
#include "../Polygon.hpp"
#include "../ClipperUtils.hpp"
#include "../Flow.hpp"
#include "../Config.hpp"
#include "../PrintConfig.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <numeric>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Slic3r {

struct ExtendedPoint
{
    Vec2d position;
    float distance;
    float curvature;
};

template<bool SCALED_INPUT, bool ADD_INTERSECTIONS, bool PREV_LAYER_BOUNDARY_OFFSET, bool SIGNED_DISTANCE, typename POINTS, typename L>
std::vector<ExtendedPoint> estimate_points_properties(const POINTS                           &input_points,
                                                      const AABBTreeLines::LinesDistancer<L> &unscaled_prev_layer,
                                                      float                                   flow_width,
                                                      float                                   max_line_length = -1.0f,
                                                      float                                   min_distance = -1.0f)
{
    bool   looped     = input_points.front() == input_points.back();
    std::function<size_t(size_t,size_t)> get_prev_index = [](size_t idx, size_t count) {
        if (idx > 0) {
            return idx - 1;
        } else
            return idx;
    };
    if (looped) {
        get_prev_index = [](size_t idx, size_t count) {
            if (idx == 0)
                idx = count;
            return --idx;
        };
    };
    std::function<size_t(size_t,size_t)> get_next_index = [](size_t idx, size_t size) {
        if (idx + 1 < size) {
            return idx + 1;
        } else
            return idx;
    };
    if (looped) {
        get_next_index = [](size_t idx, size_t count) {
            if (++idx == count)
                idx = 0;
            return idx;
        };
    };

    using P = typename POINTS::value_type;
    // ORCA:
    // minimum spacing threshold for any newly generated points
    // Setting the minimum spacing to be 25% of the flow width ensures the points are spaced far enough apart
    // to avoid micro stutters while the movement of the print head is still fine-grained enough to maintain
    // print quality.
    double min_spacing = flow_width*0.25;

    using AABBScalar = typename AABBTreeLines::LinesDistancer<L>::Scalar;
    if (input_points.empty())
        return {};
    float boundary_offset = PREV_LAYER_BOUNDARY_OFFSET ? 0.5 * flow_width : 0.0f;
    auto  maybe_unscale   = [](const P &p) { return SCALED_INPUT ? unscaled(p) : p.template cast<double>(); };

    std::vector<ExtendedPoint> points;
    points.reserve(input_points.size() * (ADD_INTERSECTIONS ? 1.5 : 1));

    {
        ExtendedPoint start_point{maybe_unscale(input_points.front())};
        auto [distance, nearest_line,
              x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(start_point.position.cast<AABBScalar>());
        start_point.distance = distance + boundary_offset;
        points.push_back(start_point);
    }
    for (size_t i = 1; i < input_points.size(); i++) {
        ExtendedPoint next_point{maybe_unscale(input_points[i])};
        auto [distance, nearest_line,
              x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(next_point.position.cast<AABBScalar>());
        next_point.distance = distance + boundary_offset;

        // Intersection handling
        if (ADD_INTERSECTIONS &&
            ((points.back().distance > boundary_offset + EPSILON) != (next_point.distance > boundary_offset + EPSILON))) {
            const ExtendedPoint &prev_point    = points.back();
            auto                 intersections = unscaled_prev_layer.template intersections_with_line<true>(
                L{prev_point.position.cast<AABBScalar>(), next_point.position.cast<AABBScalar>()});
            for (const auto &intersection : intersections) {
                ExtendedPoint p{};
                p.position = intersection.first.template cast<double>();
                p.distance = boundary_offset;
                // ORCA: Filter out points that are introduced at intersections if their distance from the previous or next point is not meaningful
                if ((p.position - prev_point.position).norm() > min_spacing &&
                    (next_point.position - p.position).norm() > min_spacing) {
                    points.push_back(p);
                }
            }
        }
        points.push_back(next_point);
    }

    // Segmentation handling
    if (PREV_LAYER_BOUNDARY_OFFSET && ADD_INTERSECTIONS) {
        std::vector<ExtendedPoint> new_points;
        new_points.reserve(points.size() * 2);
        new_points.push_back(points.front());
        for (int point_idx = 0; point_idx < int(points.size()) - 1; ++point_idx) {
            const ExtendedPoint &curr = points[point_idx];
            const ExtendedPoint &next = points[point_idx + 1];

            if ((curr.distance > -boundary_offset && curr.distance < boundary_offset + 2.0f) ||
                (next.distance > -boundary_offset && next.distance < boundary_offset + 2.0f)) {
                double line_len = (next.position - curr.position).norm();
                
                // ORCA: Segment path to smaller lines by adding additional points only if the path has an overhang that
                // will trigger a slowdown and the path is also reasonably large, i.e. 2mm in length or more
                // If there is no overhang in the start/end point, dont segment it.
                // Ignore this check if the control of segmentation for overhangs is disabled (min_distance=-1)
                if ((min_distance > 0 && ((std::abs(curr.distance) > min_distance) || (std::abs(next.distance) > min_distance)) && line_len >= 2.f) ||
                    (min_distance <= 0 && line_len > 4.0f)) {
                    double a0 = std::clamp((curr.distance + 3 * boundary_offset) / line_len, 0.0, 1.0);
                    double a1 = std::clamp(1.0f - (next.distance + 3 * boundary_offset) / line_len, 0.0, 1.0);
                    double t0 = std::min(a0, a1);
                    double t1 = std::max(a0, a1);

                    if (t0 < 1.0) {
                        Vec2d p0     = curr.position + t0 * (next.position - curr.position);
                        auto [p0_dist, p0_near_l,
                              p0_x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(p0.cast<AABBScalar>());
                        ExtendedPoint new_p{};
                        new_p.position = p0;
                        new_p.distance = float(p0_dist + boundary_offset);
                        // ORCA: only create a new point in the path if the new point overhang distance will be used to generate a speed change
                        // or if this option is disabled (min_distance<=0)
                        if( (std::abs(p0_dist) > min_distance) || (min_distance<=0)){
                            // ORCA: also filter out points that are introduced to the start of the path when their distance from the start point is
                            // not meaningful
                            if ((p0 - curr.position).norm() > min_spacing && (next.position - p0).norm() > min_spacing) {
                                new_points.push_back(new_p);
                            }
                        }
                    }
                    if (t1 > 0.0) {
                        Vec2d p1     = curr.position + t1 * (next.position - curr.position);
                        auto [p1_dist, p1_near_l,
                              p1_x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(p1.cast<AABBScalar>());
                        ExtendedPoint new_p{};
                        new_p.position = p1;
                        new_p.distance = float(p1_dist + boundary_offset);
                        // ORCA: only create a new point in the path if the new point overhang distance will be used to generate a speed change
                        // or if this option is disabled (min_distance<=0)
                        if( (std::abs(p1_dist) > min_distance) || (min_distance<=0)){
                            // ORCA: filter out points that are introduced to the end of the path when their distance from the end point is
                            // not meaningful
                            if ((p1 - curr.position).norm() > min_spacing && (next.position - p1).norm() > min_spacing) {
                                new_points.push_back(new_p);
                            }
                        }
                    }
                }
            }
            new_points.push_back(next);
        }
        points = std::move(new_points);
    }

    // Maximum line length handling
    if (max_line_length > 0) {
        std::vector<ExtendedPoint> new_points;
        new_points.reserve(points.size() * 2);
        {
            for (size_t i = 0; i + 1 < points.size(); i++) {
                const ExtendedPoint &curr = points[i];
                const ExtendedPoint &next = points[i + 1];
                new_points.push_back(curr);
                double len             = (next.position - curr.position).squaredNorm();
                double t               = sqrt((max_line_length * max_line_length) / len);
                size_t new_point_count = 1.0 / t;
                for (size_t j = 1; j < new_point_count + 1; j++) {
                    Vec2d pos  = curr.position * (1.0 - j * t) + next.position * (j * t);
                    auto [p_dist, p_near_l,
                          p_x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(pos.cast<AABBScalar>());
                    ExtendedPoint new_p{};
                    new_p.position = pos;
                    new_p.distance = float(p_dist + boundary_offset);
                    
                    // ORCA: Filter out points that are introduced if their distance from the previous or next point is not meaningful
                    if ((pos - curr.position).norm() > min_spacing && (next.position - pos).norm() > min_spacing) {
                        new_points.push_back(new_p);
                    }
                }
            }
            new_points.push_back(points.back());
        }
        points = std::move(new_points);
    }

    // Curvature calculation
    float accumulated_distance = 0;
    std::vector<float> distances_for_curvature(points.size());
    for (size_t point_idx = 0; point_idx < points.size(); ++point_idx) {
        const ExtendedPoint &a = points[point_idx];
        const ExtendedPoint &b = points[get_prev_index(point_idx, points.size())];

        distances_for_curvature[point_idx] = (b.position - a.position).norm();
        accumulated_distance += distances_for_curvature[point_idx];
    }

    if (accumulated_distance > EPSILON)
        for (float window_size : {3.0f, 9.0f, 16.0f}) {
            for (int point_idx = 0; point_idx < int(points.size()); ++point_idx) {
                ExtendedPoint &current = points[point_idx];

                Vec2d back_position = current.position;
                {
                    size_t back_point_index = point_idx;
                    float  dist_backwards   = 0;
                    while (dist_backwards < window_size * 0.5 && back_point_index != get_prev_index(back_point_index, points.size())) {
                        float line_dist = distances_for_curvature[get_prev_index(back_point_index, points.size())];
                        if (dist_backwards + line_dist > window_size * 0.5) {
                            back_position = points[back_point_index].position +
                                            (window_size * 0.5 - dist_backwards) *
                                                (points[get_prev_index(back_point_index, points.size())].position -
                                                 points[back_point_index].position)
                                                    .normalized();
                            dist_backwards += window_size * 0.5 - dist_backwards + EPSILON;
                        } else {
                            dist_backwards += line_dist;
                            back_point_index = get_prev_index(back_point_index, points.size());
                        }
                    }
                }

                Vec2d front_position = current.position;
                {
                    size_t front_point_index = point_idx;
                    float  dist_forwards     = 0;
                    while (dist_forwards < window_size * 0.5 && front_point_index != get_next_index(front_point_index, points.size())) {
                        float line_dist = distances_for_curvature[front_point_index];
                        if (dist_forwards + line_dist > window_size * 0.5) {
                            front_position = points[front_point_index].position +
                                             (window_size * 0.5 - dist_forwards) *
                                                 (points[get_next_index(front_point_index, points.size())].position -
                                                  points[front_point_index].position)
                                                     .normalized();
                            dist_forwards += window_size * 0.5 - dist_forwards + EPSILON;
                        } else {
                            dist_forwards += line_dist;
                            front_point_index = get_next_index(front_point_index, points.size());
                        }
                    }
                }

                float new_curvature = angle(current.position - back_position, front_position - current.position) / window_size;
                if (abs(current.curvature) < abs(new_curvature)) {
                    current.curvature = new_curvature;
                }
            }
        }

    return points;
}

struct ProcessedPoint
{
    Point p;
    float speed = 1.0f;
    float overlap = 1.0f;
};

class ExtrusionQualityEstimator
{
    std::unordered_map<const PrintObject *, AABBTreeLines::LinesDistancer<Linef>> prev_layer_boundaries;
    std::unordered_map<const PrintObject *, AABBTreeLines::LinesDistancer<Linef>> next_layer_boundaries;
    std::unordered_map<const PrintObject *, AABBTreeLines::LinesDistancer<CurledLine>> prev_curled_extrusions;
    std::unordered_map<const PrintObject *, AABBTreeLines::LinesDistancer<CurledLine>> next_curled_extrusions;
    // Ginger overhang_measured_on: the area printed below the current layer, what the walls are measured against
    // (bridges keep the outline). The regions of a layer can ask for different values, whatever the regions of the
    // layer below asked for: one area per value, built when the first wall needs it.
    struct WallSupport
    {
        const Layer                                                           *layer = nullptr;   // the current layer
        std::map<OverhangMeasuredOn, AABBTreeLines::LinesDistancer<Linef>>     areas;
    };
    std::unordered_map<const PrintObject *, WallSupport>                          wall_supports;
    const PrintObject                                                            *current_object;

    // Ginger: the beads of one extrusion entity as covered area, sparse infill only with count_sparse. Ironing adds no
    // material.
    static void append_printed_area(const ExtrusionEntity &entity, bool count_sparse, Polygons &out)
    {
        if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
            for (const ExtrusionEntity *e : collection->entities)
                append_printed_area(*e, count_sparse, out);
        } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
            for (const ExtrusionPath &path : loop->paths)
                append_printed_area(path, count_sparse, out);
        } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
            for (const ExtrusionPath &path : multi->paths)
                append_printed_area(path, count_sparse, out);
        } else if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
            // Round ends: two paths of one wall meeting at an angle (Arachne splits a loop where its width changes)
            // leave a wedge between butt ends whose tip reaches the centre line, and the wall above reads half
            // unsupported there. With jtRound the miter limit argument is the arc tolerance: Clipper's default
            // (0.25 scaled units) would put thousands of points on every end.
            if (path->role() != erIroning && (count_sparse || path->role() != erInternalInfill))
                polygons_append(out, offset(path->polyline, float(scale_(0.5 * path->width)) + SCALED_EPSILON, ClipperLib::jtRound,
                                            scale_(0.02), ClipperLib::etOpenRound));
        }
    }

    // Ginger: what a layer offers to the walls of the layer above. The slice outline counts its whole interior as
    // support, so a wall leaning into the part over sparse infill (or over nothing: Lightning prints no tree where no
    // top surface needs one) is never an overhang; the beads actually printed are the support.
    static ExPolygons printed_wall_support(const Layer &layer, bool count_sparse)
    {
        Polygons covered;
        for (const LayerRegion *layerm : layer.regions()) {
            append_printed_area(layerm->perimeters, count_sparse, covered);
            append_printed_area(layerm->thin_fills, count_sparse, covered);
            append_printed_area(layerm->fills, count_sparse, covered);
        }
        // Wall rib links are spliced in at G-code time from the layer plan, they are not in the perimeters: their
        // corridors are the area of the rib beads.
        for (const WallRibMerge &merge : layer.wall_ribs)
            polygons_append(covered, merge.corridors);
        return union_ex(covered);
    }

    // Ginger: the area the walls of the current layer are measured against. nullptr: measure against the outline
    // (asked for, or nothing printed below).
    const AABBTreeLines::LinesDistancer<Linef> *wall_support(OverhangMeasuredOn measured_on)
    {
        if (measured_on == omoOutline)
            return nullptr;
        WallSupport &support = wall_supports[current_object];
        if (support.layer == nullptr || support.layer->lower_layer == nullptr)
            return nullptr;
        auto it = support.areas.find(measured_on);
        if (it == support.areas.end())
            it = support.areas.emplace(measured_on, AABBTreeLines::LinesDistancer<Linef>{to_unscaled_linesf(
                     printed_wall_support(*support.layer->lower_layer, measured_on == omoAllLines))}).first;
        return it->second.get_lines().empty() ? nullptr : &it->second;
    }

    // Ginger overhang_measured_on: a wall is sampled every WALL_SUPPORT_SAMPLE widths. The overhang is otherwise read
    // at the path points and where the bead crosses a support edge only: a straight wall leaning into the part runs
    // parallel to the wall below, inside its bead, while its ends rest on the walls it meets, so its whole length
    // between two corners would read as supported.
    static constexpr float  WALL_SUPPORT_SAMPLE = 0.5f;
    // Along a wall measured against the printed support, a stretch whose speed differs from both neighbours only over
    // a short length follows them.
    // - A slowed gap shorter than WALL_SUPPORT_GAP widths between full-speed stretches is bridged by the bead (dense
    //   infill under a wall leaves gaps of about a millimetre), unless the outline overhangs there too. A segment
    //   takes the lower speed of its two ends, so one unsupported sample slows two samples' worth of wall: the gap
    //   limit sits above that.
    // - A full-speed patch shorter than WALL_SUPPORT_PATCH widths between slowed stretches (a Lightning branch meeting
    //   the wall below) holds up too little of the bead, and on a screw extruder every speed step is a flow step.
    static constexpr double WALL_SUPPORT_GAP   = 1.5;
    static constexpr double WALL_SUPPORT_PATCH = 3.;
    void follow_short_speed_runs(std::vector<ProcessedPoint> &points, float original_speed, float width, float outline_slow_distance)
    {
        // segment k runs from points[k] to points[k + 1] at points[k].speed
        struct Run { size_t first, last; bool slow; double length; };   // segments [first, last)
        auto runs_of = [&points, original_speed]() {
            std::vector<Run> runs;
            for (size_t k = 0; k + 1 < points.size();) {
                Run run{k, k, points[k].speed < original_speed - 1.f, 0.};
                for (; k + 1 < points.size() && (points[k].speed < original_speed - 1.f) == run.slow; ++k)
                    run.length += unscaled((points[k + 1].p - points[k].p).cast<double>().norm());
                run.last = k;
                runs.push_back(run);
            }
            return runs;
        };
        auto follow_neighbours = [&points](const Run &run) {
            const ProcessedPoint &before = points[run.first - 1], &after = points[run.last];
            for (size_t k = run.first; k < run.last; ++k) {
                points[k].speed   = std::min(before.speed, after.speed);
                points[k].overlap = std::min(before.overlap, after.overlap);
            }
        };
        const AABBTreeLines::LinesDistancer<Linef> &outline = prev_layer_boundaries[current_object];
        std::vector<Run> runs = runs_of();
        for (size_t r = 1; r + 1 < runs.size(); ++r) {
            const Run &run = runs[r];
            if (!run.slow || run.length >= WALL_SUPPORT_GAP * width)
                continue;
            bool outline_overhang = false;
            for (size_t k = run.first; k <= run.last && !outline_overhang; ++k)
                outline_overhang = std::get<0>(outline.distance_from_lines_extra<true>(unscaled(points[k].p))) + 0.5f * width >
                                   outline_slow_distance;
            if (!outline_overhang)
                follow_neighbours(run);
        }
        runs = runs_of();
        for (size_t r = 1; r + 1 < runs.size(); ++r)
            if (!runs[r].slow && runs[r].length < WALL_SUPPORT_PATCH * width)
                follow_neighbours(runs[r]);
    }

    // Ginger overhang_measured_on: the samples go again where they change nothing (a point on the straight line
    // between its neighbours, same speed on both sides), so the G-code is split only where the speed changes. The
    // merged stretch keeps the lowest overlap of its pieces (overhang fan).
    static void drop_unneeded_points(std::vector<ProcessedPoint> &points)
    {
        if (points.size() < 3)
            return;
        std::vector<ProcessedPoint> kept;
        kept.reserve(points.size());
        kept.push_back(points.front());
        for (size_t k = 1; k + 1 < points.size(); ++k) {
            ProcessedPoint &a = kept.back();
            const ProcessedPoint &b = points[k], &c = points[k + 1];
            const Vec2d ab = (b.p - a.p).cast<double>(), ac = (c.p - a.p).cast<double>();
            const bool on_line = std::abs(cross2(ab, ac)) <= SCALED_EPSILON * ac.norm() && ab.dot(ac) > 0. && ab.squaredNorm() < ac.squaredNorm();
            if (on_line && a.speed == b.speed)
                a.overlap = std::min(a.overlap, b.overlap);
            else
                kept.push_back(b);
        }
        kept.push_back(points.back());
        points = std::move(kept);
    }

public:
    void set_current_object(const PrintObject *object) { current_object = object; }

    void prepare_for_new_layer(const PrintObject * obj, const Layer *layer)
    {
        if (layer == nullptr) return;
        const PrintObject *object = obj;
        prev_layer_boundaries[object] = next_layer_boundaries[object];
        next_layer_boundaries[object] = AABBTreeLines::LinesDistancer<Linef>{to_unscaled_linesf(layer->lslices)};
        prev_curled_extrusions[object] = next_curled_extrusions[object];
        next_curled_extrusions[object] = AABBTreeLines::LinesDistancer<CurledLine>{layer->curled_lines};
        wall_supports[object] = WallSupport{layer, {}};
    }

    std::vector<ProcessedPoint> estimate_extrusion_quality(const ExtrusionPath                &path,
                                                           const ConfigOptionPercents         &overlaps,
                                                           const ConfigOptionFloatsOrPercents &speeds,
                                                           float                               ext_perimeter_speed,
                                                           float                               original_speed,
                                                           bool								   slowdown_for_curled_edges,
                                                           OverhangMeasuredOn                  measured_on = omoOutline)
    {
        // Ginger overhang_measured_on: a wall is measured against what the layer below printed
        const AABBTreeLines::LinesDistancer<Linef> *prev_support = this->wall_support(measured_on);
        const bool use_wall_support = prev_support != nullptr;
        if (!use_wall_support)
            prev_support = &prev_layer_boundaries[current_object];
        size_t                               speed_sections_count = std::min(overlaps.values.size(), speeds.values.size());
        std::vector<std::pair<float, float>> speed_sections;
        
        
        
        for (size_t i = 0; i < speed_sections_count; i++) {
            float distance = path.width * (1.0 - (overlaps.get_at(i) / 100.0));
            float speed    = speeds.get_at(i).percent ? (ext_perimeter_speed * speeds.get_at(i).value / 100.0) : speeds.get_at(i).value;
            speed_sections.push_back({distance, speed});
        }
        std::sort(speed_sections.begin(), speed_sections.end(),
                  [](const std::pair<float, float> &a, const std::pair<float, float> &b) { 
                    if (a.first == b.first) {
                        return a.second > b.second;
                    }
                    return a.first < b.first; });

        std::pair<float, float> last_section{INFINITY, 0};
        for (auto &section : speed_sections) {
            if (section.first == last_section.first) {
                section.second = last_section.second;
            } else {
                last_section = section;
            }
        }
        
        // Orca: Find the smallest overhang distance where speed adjustments begin
        float smallest_distance_with_lower_speed = std::numeric_limits<float>::infinity(); // Initialize to a large value
        bool found = false;
        for (const auto& section : speed_sections) {
            if (section.second <= original_speed) {
                if (section.first < smallest_distance_with_lower_speed) {
                    smallest_distance_with_lower_speed = section.first;
                    found = true;
                }
            }
        }

        // If a meaningful (i.e. needing slowdown) overhang distance was not found, then we shouldn't split the lines
        if (!found)
            smallest_distance_with_lower_speed=-1.f;

        // Orca: Pass to the point properties estimator the smallest ovehang distance that triggers a slowdown (smallest_distance_with_lower_speed)
        std::vector<ExtendedPoint> extended_points = estimate_points_properties<true, true, true, true>
                                                                (path.polyline.points,
                                                                 *prev_support,
                                                                 path.width,
                                                                 use_wall_support ? WALL_SUPPORT_SAMPLE * path.width : -1.f,
                                                                 smallest_distance_with_lower_speed);
        const auto width_inv = 1.0f / path.width;
        std::vector<ProcessedPoint> processed_points;
        processed_points.reserve(extended_points.size());
        for (size_t i = 0; i < extended_points.size(); i++) {
            const ExtendedPoint &curr = extended_points[i];
            const ExtendedPoint &next = extended_points[i + 1 < extended_points.size() ? i + 1 : i];
            
            float artificial_distance_to_curled_lines = 0.0;
            if(slowdown_for_curled_edges) {
            	// The following code artifically increases the distance to provide slowdown for extrusions that are over curled lines
            	const double dist_limit = 10.0 * path.width;
				{
				Vec2d middle = 0.5 * (curr.position + next.position);
				auto line_indices = prev_curled_extrusions[current_object].all_lines_in_radius(Point::new_scale(middle), scale_(dist_limit));
					if (!line_indices.empty()) {
						double len   = (next.position - curr.position).norm();
						// For long lines, there is a problem with the additional slowdown. If by accident, there is small curled line near the middle of this long line
                    	//  The whole segment gets slower unnecesarily. For these long lines, we do additional check whether it is worth slowing down.
                    	// NOTE that this is still quite rough approximation, e.g. we are still checking lines only near the middle point
                    	// TODO maybe split the lines into smaller segments before running this alg? but can be demanding, and GCode will be huge
                    	if (len > 2) {
                        	Vec2d dir   = Vec2d(next.position - curr.position) / len;
                        	Vec2d right = Vec2d(-dir.y(), dir.x());

                        	Polygon box_of_influence = {
                            	scaled(Vec2d(curr.position + right * dist_limit)),
                            	scaled(Vec2d(next.position + right * dist_limit)),
                            	scaled(Vec2d(next.position - right * dist_limit)),
                            	scaled(Vec2d(curr.position - right * dist_limit)),
                        	};

                        	double projected_lengths_sum = 0;
                        	for (size_t idx : line_indices) {
                            	const CurledLine &line   = prev_curled_extrusions[current_object].get_line(idx);
                            	Lines             inside = intersection_ln({{line.a, line.b}}, {box_of_influence});
                            	if (inside.empty())
                                	continue;
                            	double projected_length = abs(dir.dot(unscaled(Vec2d((inside.back().b - inside.back().a).cast<double>()))));
                            	projected_lengths_sum += projected_length;
                        	}
                        	if (projected_lengths_sum < 0.4 * len) {
                            	line_indices.clear();
                        	}
                    	}
                    
                    	for (size_t idx : line_indices) {
                        	const CurledLine &line                 = prev_curled_extrusions[current_object].get_line(idx);
                        	float             distance_from_curled = unscaled(line_alg::distance_to(line, Point::new_scale(middle)));
                        	float             dist                 = path.width * (1.0 - (distance_from_curled / dist_limit)) *
                                     (1.0 - (distance_from_curled / dist_limit)) *
                                     (line.curled_height / (path.height * 10.0f)); // max_curled_height_factor from SupportSpotGenerator
                        	artificial_distance_to_curled_lines = std::max(artificial_distance_to_curled_lines, dist);
                    	}
					}
				}
			}	

            auto calculate_speed = [&speed_sections, &original_speed](float distance) {
                float final_speed;
                if (distance <= speed_sections.front().first) {
                    final_speed = original_speed;
                } else if (distance >= speed_sections.back().first) {
                    final_speed = speed_sections.back().second;
                } else {
                    size_t section_idx = 0;
                    while (distance > speed_sections[section_idx + 1].first) {
                        section_idx++;
                    }
                    float t = (distance - speed_sections[section_idx].first) /
                              (speed_sections[section_idx + 1].first - speed_sections[section_idx].first);
                    t           = std::clamp(t, 0.0f, 1.0f);
                    final_speed = (1.0f - t) * speed_sections[section_idx].second + t * speed_sections[section_idx + 1].second;
                }
                return round(final_speed);
            };
            
            float extrusion_speed = std::min(calculate_speed(curr.distance), calculate_speed(next.distance));
            // ORCA: Clamp resulting speed to lowest of calculated speed based on the overhang values and the current speed
            // Fixes bug where resulting overhang speed is higher than the current speed due to (for example) volumetric flow limits.
            extrusion_speed = std::min(extrusion_speed, original_speed);
            
            if(slowdown_for_curled_edges) {
                float curled_speed = calculate_speed(artificial_distance_to_curled_lines);
            	extrusion_speed       = std::min(curled_speed, extrusion_speed); // adjust extrusion speed based on what is smallest - the calculated overhang speed or the artificial curled speed
            }
            
            float overlap = std::min(1 - (curr.distance+artificial_distance_to_curled_lines) * width_inv, 1 - (next.distance+artificial_distance_to_curled_lines) * width_inv);
			
            processed_points.push_back({ scaled(curr.position), extrusion_speed, overlap });
        }
        if (use_wall_support) {
            follow_short_speed_runs(processed_points, original_speed, path.width, smallest_distance_with_lower_speed);
            drop_unneeded_points(processed_points);
        }
        return processed_points;
    }
};

} // namespace Slic3r

#endif // slic3r_ExtrusionProcessor_hpp_
