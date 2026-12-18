#include <chrono>
#include <atomic>
#include "BoundingBox.hpp"
#include "Config.hpp"
#include "Polygon.hpp"
#include "PrintConfig.hpp"
#include "libslic3r.h"
#include "I18N.hpp"
#include "GCode.hpp"
#include "Exception.hpp"
#include "ExtrusionEntity.hpp"
#include "EdgeGrid.hpp"
#include "Geometry/ConvexHull.hpp"
#include "GCode/PrintExtents.hpp"
#include "GCode/Thumbnails.hpp"
#include "GCode/WipeTower.hpp"
#include "ShortestPath.hpp"
#include "Print.hpp"
#include "Utils.hpp"
#include "WallRibs.hpp"
#include "ClipperUtils.hpp"
#include "libslic3r.h"
#include "LocalesUtils.hpp"
#include "libslic3r/format.hpp"
#include "Time.hpp"
#include "GCode/ExtrusionProcessor.hpp"
#include "GCode/PelletScrewLaw.hpp" // Pellet screw law (Ginger), MVP stage
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <iostream>
#include <math.h>
#include <stdlib.h>
#include <string>
#include <utility>
#include <string_view>

#include <regex>
#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/find.hpp>
#include <boost/foreach.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/beast/core/detail/base64.hpp>

#include <boost/nowide/iostream.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/cstdlib.hpp>

#include "SVG.hpp"

#include <tbb/parallel_for.h>
// Intel redesigned some TBB interface considerably when merging TBB with their oneAPI set of libraries, see GH #7332.
// We are using quite an old TBB 2017 U7. Before we update our build servers, let's use the old API, which is deprecated in up to date TBB.
#if ! defined(TBB_VERSION_MAJOR)
    #include <tbb/version.h>
#endif
#if ! defined(TBB_VERSION_MAJOR)
    static_assert(false, "TBB_VERSION_MAJOR not defined");
#endif
#if TBB_VERSION_MAJOR >= 2021
    #include <tbb/parallel_pipeline.h>
    using slic3r_tbb_filtermode = tbb::filter_mode;
#else
    #include <tbb/pipeline.h>
    using slic3r_tbb_filtermode = tbb::filter;
#endif

#include <Shiny/Shiny.h>

#include "miniz_extension.hpp"

using namespace std::literals::string_view_literals;

#if 0
// Enable debugging and asserts, even in the release build.
#define DEBUG
#define _DEBUG
#undef NDEBUG
#endif

#include <assert.h>

// GINGER_SP_PROFILE=1: cronometro per fase dell'export G-code single path (osservazione pura;
// senza la variabile costa un branch cached per scope). Dump a fine processo, come il profiler
// del connettore in FillBase.cpp.
namespace {
struct GCodeSPProfile {
    enum Phase : unsigned { phExport, phLayer, phPerimeters, phSeamPlan, phInfillRouted, phRoutedPrep, phRoutedAbsorb, phRoutedDecide, phRoutedTour, phSupport, phPressureEq, phCooling, phPAProc, phOutput, phSeamPlacer, phProcessor, N };
    static const char *name(unsigned i) {
        static const char *n[N] = { "do_export", "process_layer(generator)", "perimeters", "seam_plan(routed plan mode)", "infill_routed(emission)", "routed: unita' e campioni", "routed: assorbibilita'", "routed: decisions (assign/absorb)", "routed: build_tour", "support", "filter: pressure_equalizer", "filter: cooling", "filter: pa_processor", "filter: output write", "SeamPlacer::init", "GCodeProcessor::finalize" };
        return n[i];
    }
    std::atomic<uint64_t> ns[N] {}, cnt[N] {};
    static bool enabled() { static const bool on = std::getenv("GINGER_SP_PROFILE") != nullptr; return on; }
    static GCodeSPProfile &get() {
        static GCodeSPProfile p;
        static const bool reg = [] { std::atexit(&GCodeSPProfile::dump); return true; }();
        (void)reg;
        return p;
    }
    static void dump() {
        GCodeSPProfile &p = get();
        fprintf(stderr, "[SPPROF] ============ single-path G-code export profile ============%s", "\n");
        for (unsigned i = 0; i < N; ++ i)
            fprintf(stderr, "[SPPROF] %-36s %9.3f s  (%llu calls)%s", name(i), p.ns[i].load() * 1e-9, (unsigned long long)p.cnt[i].load(), "\n");
    }
    struct Scope {
        unsigned ph; std::chrono::steady_clock::time_point t0; bool on;
        explicit Scope(unsigned ph_) : ph(ph_), on(GCodeSPProfile::enabled()) { if (on) t0 = std::chrono::steady_clock::now(); }
        ~Scope() { if (on) { auto &p = GCodeSPProfile::get(); p.ns[ph] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()); ++ p.cnt[ph]; } }
    };
};
} // namespace

// Ginger single path: variabili d'ambiente del router lette UNA volta (prima erano 19 letture sparse,
// 7 della sola GINGER_SP_ROUTEDBG). Vedi docs/ginger/DFM.md sezione 7.
struct SinglePathEnv
{
    bool   route_dbg;      // GINGER_SP_ROUTEDBG: righe [ROUTE]
    double touch_w;        // GINGER_SP_TOUCH_W: reach dei contatti in cordoni (corsia veloce), default 12
    double extent_w;       // GINGER_SP_EXTENT_W: estensione (capi) oltre cui un path/atomica e' "maggiore", default 24
    double change_w;       // GINGER_SP_CHANGE_W: peso dei salti di cambio layer nel piano e nel tour isole, default 1.5
    bool   tour;           // GINGER_SP_TOUR: ordine a tour dei maggiori (0 = greedy)
    bool   tour_seam;      // GINGER_SP_TOUR_SEAM: seam del wall dal piano del tour
    int    depth;          // GINGER_SP_DEPTH: profondita' di sospensione annidata (1 = nessuna; 4 misurato peggiore)
    double seam_lookahead; // GINGER_SP_SEAM_LOOKAHEAD: peso del layer sopra nella seam con rib, default 0.01
    static const SinglePathEnv &get() { static const SinglePathEnv e = read(); return e; }
    static SinglePathEnv read() {
        auto num  = [](const char *k, double d) { const char *v = std::getenv(k); return v ? std::atof(v) : d; };
        auto flag = [](const char *k, bool d)   { const char *v = std::getenv(k); return v ? std::atoi(v) != 0 : d; };
        SinglePathEnv e;
        e.route_dbg      = std::getenv("GINGER_SP_ROUTEDBG") != nullptr;
        e.touch_w        = num("GINGER_SP_TOUCH_W", 12.);
        e.extent_w       = num("GINGER_SP_EXTENT_W", 24.);
        e.change_w       = num("GINGER_SP_CHANGE_W", 1.5);
        e.tour           = flag("GINGER_SP_TOUR", true);
        e.tour_seam      = flag("GINGER_SP_TOUR_SEAM", true);
        e.depth          = int(num("GINGER_SP_DEPTH", 1.));
        e.seam_lookahead = num("GINGER_SP_SEAM_LOOKAHEAD", 0.01);
        return e;
    }
};


namespace Slic3r {

    //! macro used to mark string used at localization,
    //! return same string
#define L(s) (s)
#define _(s) Slic3r::I18N::translate(s)

static const float g_min_purge_volume = 100.f;
static const float g_purge_volume_one_time = 135.f;
static const int g_max_flush_count = 4;
// static const size_t g_max_label_object = 64;

Vec2d travel_point_1;
Vec2d travel_point_2;
Vec2d travel_point_3;

static std::vector<Vec2d> get_path_of_change_filament(const Print& print)
{
    // give safe value in case there is no start_end_points in config
    std::vector<Vec2d> out_points;
    out_points.emplace_back(Vec2d(54, 0));
    out_points.emplace_back(Vec2d(54, 0));
    out_points.emplace_back(Vec2d(54, 245));

    // get the start_end_points from config (20, -3) (54, 245)
    Pointfs points = print.config().start_end_points.values;
    if (points.size() != 2)
        return out_points;

    Vec2d start_point  = points[0];
    Vec2d end_point    = points[1];

    // the cutter area size(18, 28)
    Pointfs excluse_area = print.config().bed_exclude_area.values;
    if (excluse_area.size() != 4)
        return out_points;

    double cutter_area_x = excluse_area[2].x() + 2;
    double cutter_area_y = excluse_area[2].y() + 2;

    double start_x_position = start_point.x();
    double end_x_position   = end_point.x();
    double end_y_position   = end_point.y();

    bool can_travel_form_left = true;

    // step 1: get the x-range intervals of all objects
    std::vector<std::pair<double, double>> object_intervals;
    for (PrintObject *print_object : print.objects()) {
        const PrintInstances &print_instances = print_object->instances();
        BoundingBoxf3 bounding_box = print_instances[0].model_instance->get_object()->bounding_box_exact();

        if (bounding_box.min.x() < start_x_position && bounding_box.min.y() < cutter_area_y)
            can_travel_form_left = false;

        std::pair<double, double> object_scope = std::make_pair(bounding_box.min.x() - 2, bounding_box.max.x() + 2);
        if (object_intervals.empty())
            object_intervals.push_back(object_scope);
        else {
            std::vector<std::pair<double, double>> new_object_intervals;
            bool intervals_intersect = false;
            std::pair<double, double>              new_merged_scope;
            for (auto object_interval : object_intervals) {
                if (object_interval.second >= object_scope.first && object_interval.first <= object_scope.second) {
                    if (intervals_intersect) {
                        new_merged_scope = std::make_pair(std::min(object_interval.first, new_merged_scope.first), std::max(object_interval.second, new_merged_scope.second));
                    } else { // it is the first intersection
                        new_merged_scope = std::make_pair(std::min(object_interval.first, object_scope.first), std::max(object_interval.second, object_scope.second));
                    }
                    intervals_intersect = true;
                } else {
                    new_object_intervals.push_back(object_interval);
                }
            }

            if (intervals_intersect) {
                new_object_intervals.push_back(new_merged_scope);
                object_intervals = new_object_intervals;
            } else
                object_intervals.push_back(object_scope);
        }
    }

    // step 2: get the available x-range
    std::sort(object_intervals.begin(), object_intervals.end(),
              [](const std::pair<double, double> &left, const std::pair<double, double> &right) {
            return left.first < right.first;
    });
    std::vector<std::pair<double, double>> available_intervals;
    double                                 start_position = 0;
    for (auto object_interval : object_intervals) {
        if (object_interval.first > start_position)
            available_intervals.push_back(std::make_pair(start_position, object_interval.first));
        start_position = object_interval.second;
    }
    available_intervals.push_back(std::make_pair(start_position, 255));

    // step 3: get the nearest path
    double new_path     = 255;
    for (auto available_interval : available_intervals) {
        if (available_interval.first > end_x_position) {
            double distance = available_interval.first - end_x_position;
            new_path        = abs(end_x_position - new_path) < distance ? new_path : available_interval.first;
            break;
        } else {
            if (available_interval.second >= end_x_position) {
                new_path = end_x_position;
                break;
            } else if (!can_travel_form_left && available_interval.second < start_x_position) {
                continue;
            } else {
                new_path     = available_interval.second;
            }
        }
    }

    // step 4: generate path points  (new_path == start_x_position means not need to change path)
    Vec2d out_point_1;
    Vec2d out_point_2;
    Vec2d out_point_3;
    if (new_path < start_x_position) {
        out_point_1 = Vec2d(start_x_position, cutter_area_y);
        out_point_2 = Vec2d(new_path, cutter_area_y);
        out_point_3 = Vec2d(new_path, end_y_position);
    } else {
        out_point_1 = Vec2d(new_path, 0);
        out_point_2 = Vec2d(new_path, 0);
        out_point_3 = Vec2d(new_path, end_y_position);
    }

    out_points.clear();
    out_points.emplace_back(out_point_1);
    out_points.emplace_back(out_point_2);
    out_points.emplace_back(out_point_3);

    return out_points;
}

// Only add a newline in case the current G-code does not end with a newline.
    static inline void check_add_eol(std::string& gcode)
    {
        if (!gcode.empty() && gcode.back() != '\n')
            gcode += '\n';
    }


    // Return true if tch_prefix is found in custom_gcode
    static bool custom_gcode_changes_tool(const std::string& custom_gcode, const std::string& tch_prefix, unsigned next_extruder)
    {
        bool ok = false;
        size_t from_pos = 0;
        size_t pos = 0;
        while ((pos = custom_gcode.find(tch_prefix, from_pos)) != std::string::npos) {
            if (pos + 1 == custom_gcode.size())
                break;
            from_pos = pos + 1;
            // only whitespace is allowed before the command
            while (--pos < custom_gcode.size() && custom_gcode[pos] != '\n') {
                if (!std::isspace(custom_gcode[pos]))
                    goto NEXT;
            }
            {
                // we should also check that the extruder changes to what was expected
                std::istringstream ss(custom_gcode.substr(from_pos, std::string::npos));
                unsigned num = 0;
                if (ss >> num)
                    ok = (num == next_extruder);
            }
        NEXT:;
        }
        return ok;
    }

    std::string OozePrevention::pre_toolchange(GCode& gcodegen)
    {
        std::string gcode;

        unsigned int extruder_id = gcodegen.writer().extruder()->id();
        const auto& filament_idle_temp = gcodegen.config().idle_temperature;
        if (filament_idle_temp.get_at(extruder_id) == 0) {
            // There is no idle temperature defined in filament settings.
            // Use the delta value from print config.
            if (gcodegen.config().standby_temperature_delta.value != 0) {
                // we assume that heating is always slower than cooling, so no need to block
                gcode += gcodegen.writer().set_temperature
                (this->_get_temp(gcodegen) + gcodegen.config().standby_temperature_delta.value, false, extruder_id);
                gcode.pop_back();
                gcode += " ;cooldown\n"; // this is a marker for GCodeProcessor, so it can supress the commands when needed
            }
        } else {
            // Use the value from filament settings. That one is absolute, not delta.
            gcode += gcodegen.writer().set_temperature(filament_idle_temp.get_at(extruder_id), false, extruder_id);
            gcode.pop_back();
            gcode += " ;cooldown\n"; // this is a marker for GCodeProcessor, so it can supress the commands when needed
        }

        return gcode;
    }

    std::string OozePrevention::post_toolchange(GCode& gcodegen)
    {
        return (gcodegen.config().standby_temperature_delta.value != 0) ?
            gcodegen.writer().set_temperature(this->_get_temp(gcodegen), true, gcodegen.writer().extruder()->id()) :
            std::string();
    }

    int OozePrevention::_get_temp(const GCode &gcodegen) const
    {
        // First layer temperature should be used when on the first layer (obviously) and when
        // "other layers" is set to zero (which means it should not be used).
        return (gcodegen.layer() == nullptr || gcodegen.layer()->id() == 0
             || gcodegen.config().nozzle_temperature.get_at(gcodegen.writer().extruder()->id()) == 0)
            ? gcodegen.config().nozzle_temperature_initial_layer.get_at(gcodegen.writer().extruder()->id())
            : gcodegen.config().nozzle_temperature.get_at(gcodegen.writer().extruder()->id());
    }
    
    // Orca:
    // Function to calculate the excess retraction length that should be retracted either before or after wiping
    // in order for the wipe operation to respect the filament retraction speed
    Wipe::RetractionValues Wipe::calculateWipeRetractionLengths(GCode& gcodegen, bool toolchange) {
        auto& writer = gcodegen.writer();
        auto& config = gcodegen.config();
        auto extruder = writer.extruder();
        auto extruder_id = extruder->id();
        auto last_pos = gcodegen.last_pos();
        
        // Declare & initialize retraction lengths
        double retraction_length_remaining = 0,
                retractionBeforeWipe = 0,
                retractionDuringWipe = 0;
        
        // initialise the remaining retraction amount with the full retraction amount.
        retraction_length_remaining = toolchange ? extruder->retract_length_toolchange() : extruder->retraction_length();
        
        // nothing to retract - return early
        if(retraction_length_remaining <=EPSILON) return {0.f,0.f};
        
        // calculate retraction before wipe distance from the user setting. Keep adding to this variable any excess retraction needed
        // to be performed before the wipe.
        retractionBeforeWipe = retraction_length_remaining * extruder->retract_before_wipe();
        retraction_length_remaining -= retractionBeforeWipe; // subtract it from the remaining retraction length
        
        // all of the retraction is to be done before the wipe
        if(retraction_length_remaining <=EPSILON) return {retractionBeforeWipe,0.f};
        
        // Calculate wipe speed
        double wipe_speed = config.role_based_wipe_speed ? writer.get_current_speed() / 60.0 : config.get_abs_value("wipe_speed");
        wipe_speed = std::max(wipe_speed, 10.0);

        // Process wipe path & calculate wipe path length
        double wipe_dist = scale_(config.wipe_distance.get_at(extruder_id));
        Polyline wipe_path = {last_pos};
        wipe_path.append(this->path.points.begin() + 1, this->path.points.end());
        double wipe_path_length = std::min(wipe_path.length(), wipe_dist);

        // Calculate the maximum retraction amount during wipe
        retractionDuringWipe = config.retraction_speed.get_at(extruder_id) * unscale_(wipe_path_length) / wipe_speed;
        // If the maximum retraction amount during wipe is too small, return 0 and retract everything prior to the wipe.
        if(retractionDuringWipe <= EPSILON) return {retractionBeforeWipe,0.f};
        
        // If the maximum retraction amount during wipe is greater than any remaining retraction length
        // return the remaining retraction length to be retracted during the wipe
        if (retractionDuringWipe - retraction_length_remaining > EPSILON) return {retractionBeforeWipe,retraction_length_remaining};
        
        // We will always proceed with incrementing the retraction amount before wiping with the difference
        // and return the maximum allowed wipe amount to be retracted during the wipe move
        retractionBeforeWipe += retraction_length_remaining - retractionDuringWipe;
        return {retractionBeforeWipe, retractionDuringWipe};
    }

    std::string Wipe::wipe(GCode& gcodegen,double length, bool toolchange, bool is_last)
    {
        std::string gcode;

        /*  Reduce feedrate a bit; travel speed is often too high to move on existing material.
            Too fast = ripping of existing material; too slow = short wipe path, thus more blob.  */
        double _wipe_speed = gcodegen.config().get_abs_value("wipe_speed");// gcodegen.writer().config.travel_speed.value * 0.8;
        if(gcodegen.config().role_based_wipe_speed)
            _wipe_speed = gcodegen.writer().get_current_speed() / 60.0;
        if(_wipe_speed < 10)
            _wipe_speed = 10;


        //SoftFever: allow 100% retract before wipe
        if (length >= 0)
        {
            /*  Calculate how long we need to travel in order to consume the required
                amount of retraction. In other words, how far do we move in XY at wipe_speed
                for the time needed to consume retraction_length at retraction_speed?  */
            // BBS
            double wipe_dist = scale_(gcodegen.config().wipe_distance.get_at(gcodegen.writer().extruder()->id()));
            
            /*  Take the stored wipe path and replace first point with the current actual position
                (they might be different, for example, in case of loop clipping).  */
            Polyline wipe_path;
            wipe_path.append(gcodegen.last_pos());
            wipe_path.append(
                this->path.points.begin() + 1,
                this->path.points.end()
            );

            wipe_path.clip_end(wipe_path.length() - wipe_dist);

            // subdivide the retraction in segments
            if (!wipe_path.empty()) {
                // BBS. Handle short path case.
                if (wipe_path.length() < wipe_dist) {
                    wipe_dist = wipe_path.length();
                    //BBS: avoid to divide 0
                    wipe_dist = wipe_dist < EPSILON ? EPSILON : wipe_dist;
                }

                // add tag for processor
                gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start) + "\n";
                //BBS: don't need to enable cooling makers when this is the last wipe. Because no more cooling layer will clean this "_WIPE"
                //Softfever:
                std::string cooling_mark = "";
                if (gcodegen.enable_cooling_markers() && !is_last)
                    cooling_mark = /*gcodegen.config().role_based_wipe_speed ? ";_EXTERNAL_PERIMETER" : */";_WIPE";

                gcode += gcodegen.writer().set_speed(_wipe_speed * 60, "", cooling_mark);
                for (const Line& line : wipe_path.lines()) {
                    double segment_length = line.length();
                    double dE = length * (segment_length / wipe_dist);
                    //BBS: fix this FIXME
                    //FIXME one shall not generate the unnecessary G1 Fxxx commands, here wipe_speed is a constant inside this cycle.
                    // Is it here for the cooling markers? Or should it be outside of the cycle?
                    //gcode += gcodegen.writer().set_speed(wipe_speed * 60, "", gcodegen.enable_cooling_markers() ? ";_WIPE" : "");
                    gcode += gcodegen.writer().extrude_to_xy(
                        gcodegen.point_to_gcode(line.b),
                        -dE,
                        "wipe and retract"
                    );
                }
                // add tag for processor
                gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_End) + "\n";
                gcodegen.set_last_pos(wipe_path.points.back());
            }

            // prevent wiping again on same path
            this->reset_path();
        }

        return gcode;
    }

    static inline Point wipe_tower_point_to_object_point(GCode& gcodegen, const Vec2f& wipe_tower_pt)
    {
        return Point(scale_(wipe_tower_pt.x() - gcodegen.origin()(0)), scale_(wipe_tower_pt.y() - gcodegen.origin()(1)));
    }

    std::string WipeTowerIntegration::append_tcr(GCode &gcodegen, const WipeTower::ToolChangeResult &tcr, int new_extruder_id, double z) const
    {
        if (new_extruder_id != -1 && new_extruder_id != tcr.new_tool)
            throw Slic3r::InvalidArgument("Error: WipeTowerIntegration::append_tcr was asked to do a toolchange it didn't expect.");

        std::string gcode;

        // Toolchangeresult.gcode assumes the wipe tower corner is at the origin (except for priming lines)
        // We want to rotate and shift all extrusions (gcode postprocessing) and starting and ending position
        float alpha = m_wipe_tower_rotation / 180.f * float(M_PI);

        auto transform_wt_pt = [&alpha, this](const Vec2f &pt) -> Vec2f {
            Vec2f out = Eigen::Rotation2Df(alpha) * pt;
            out += m_wipe_tower_pos;
            return out;
        };

        Vec2f start_pos = tcr.start_pos;
        Vec2f end_pos   = tcr.end_pos;
        if (!tcr.priming) {
            start_pos = transform_wt_pt(start_pos);
            end_pos   = transform_wt_pt(end_pos);
        }

        Vec2f wipe_tower_offset   = tcr.priming ? Vec2f::Zero() : m_wipe_tower_pos;
        float wipe_tower_rotation = tcr.priming ? 0.f : alpha;

        std::string tcr_rotated_gcode = post_process_wipe_tower_moves(tcr, wipe_tower_offset, wipe_tower_rotation);

        // BBS: add partplate logic
        Vec2f plate_origin_2d(m_plate_origin(0), m_plate_origin(1));

        // BBS: toolchange gcode will move to start_pos,
        // so only perform movement when printing sparse partition to support upper layer.
        // start_pos is the position in plate coordinate.
        if (!tcr.priming && tcr.is_finish_first) {
            // Move over the wipe tower.
            gcode += gcodegen.retract();
            gcodegen.m_avoid_crossing_perimeters.use_external_mp_once();
            gcode += gcodegen.travel_to(wipe_tower_point_to_object_point(gcodegen, start_pos + plate_origin_2d), erMixed,
                                        "Travel to a Wipe Tower");
            gcode += gcodegen.unretract();
        }

        // BBS: if needed, write the gcode_label_objects_end then priming tower, if the retract, didn't did it.
        gcodegen.m_writer.add_object_end_labels(gcode);

        double current_z = gcodegen.writer().get_position().z();
        if (z == -1.) // in case no specific z was provided, print at current_z pos
            z = current_z;
        if (!is_approx(z, current_z)) {
            gcode += gcodegen.writer().retract();
            gcode += gcodegen.writer().travel_to_z(z, "Travel down to the last wipe tower layer.");
            gcode += gcodegen.writer().unretract();
        }

        // Process the end filament gcode.
        std::string end_filament_gcode_str;
        if (gcodegen.writer().extruder() != nullptr) {
            // Process the custom filament_end_gcode in case of single_extruder_multi_material.
            unsigned int       old_extruder_id    = gcodegen.writer().extruder()->id();
            const std::string &filament_end_gcode = gcodegen.config().filament_end_gcode.get_at(old_extruder_id);
            if (gcodegen.writer().extruder() != nullptr && !filament_end_gcode.empty()) {
                end_filament_gcode_str = gcodegen.placeholder_parser_process("filament_end_gcode", filament_end_gcode, old_extruder_id);
                check_add_eol(end_filament_gcode_str);
            }
        }
        // BBS: increase toolchange count
        gcodegen.m_toolchange_count++;

        // BBS: should be placed before toolchange parsing
        std::string toolchange_retract_str = gcodegen.retract(true, false);
        check_add_eol(toolchange_retract_str);

        // Process the custom change_filament_gcode. If it is empty, provide a simple Tn command to change the filament.
        // Otherwise, leave control to the user completely.
        std::string        toolchange_gcode_str;
        const std::string &change_filament_gcode = gcodegen.config().change_filament_gcode.value;
        //        m_max_layer_z = std::max(m_max_layer_z, tcr.print_z);
        if (!change_filament_gcode.empty()) {
            DynamicConfig config;
            int           previous_extruder_id = gcodegen.writer().extruder() ? (int) gcodegen.writer().extruder()->id() : -1;
            config.set_key_value("previous_extruder", new ConfigOptionInt(previous_extruder_id));
            config.set_key_value("next_extruder", new ConfigOptionInt((int) new_extruder_id));
            config.set_key_value("layer_num", new ConfigOptionInt(gcodegen.m_layer_index));
            config.set_key_value("layer_z", new ConfigOptionFloat(tcr.print_z));
            config.set_key_value("toolchange_z", new ConfigOptionFloat(z));
            //            config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
            // BBS
            {
                GCodeWriter     &gcode_writer = gcodegen.m_writer;
                FullPrintConfig &full_config  = gcodegen.m_config;
                float old_retract_length = gcode_writer.extruder() != nullptr ? full_config.retraction_length.get_at(previous_extruder_id) :
                                                                                0;
                float new_retract_length = full_config.retraction_length.get_at(new_extruder_id);
                float old_retract_length_toolchange = gcode_writer.extruder() != nullptr ?
                                                          full_config.retract_length_toolchange.get_at(previous_extruder_id) :
                                                          0;
                float new_retract_length_toolchange = full_config.retract_length_toolchange.get_at(new_extruder_id);
                int   old_filament_temp             = gcode_writer.extruder() != nullptr ?
                                                          (gcodegen.on_first_layer() ?
                                                               full_config.nozzle_temperature_initial_layer.get_at(previous_extruder_id) :
                                                               full_config.nozzle_temperature.get_at(previous_extruder_id)) :
                                                          210;
                int   new_filament_temp = gcodegen.on_first_layer() ? full_config.nozzle_temperature_initial_layer.get_at(new_extruder_id) :
                                                                      full_config.nozzle_temperature.get_at(new_extruder_id);
                Vec3d nozzle_pos        = gcode_writer.get_position();

                float purge_volume  = tcr.purge_volume < EPSILON ? 0 : std::max(tcr.purge_volume, g_min_purge_volume);
                float filament_area = float((M_PI / 4.f) * pow(full_config.filament_diameter.get_at(new_extruder_id), 2));
                float purge_length  = purge_volume / filament_area;

                int old_filament_e_feedrate = gcode_writer.extruder() != nullptr ?
                                                  (int) (60.0 * full_config.filament_max_volumetric_speed.get_at(previous_extruder_id) /
                                                         filament_area) :
                                                  200;
                old_filament_e_feedrate     = old_filament_e_feedrate == 0 ? 100 : old_filament_e_feedrate;
                int new_filament_e_feedrate = (int) (60.0 * full_config.filament_max_volumetric_speed.get_at(new_extruder_id) /
                                                     filament_area);
                new_filament_e_feedrate     = new_filament_e_feedrate == 0 ? 100 : new_filament_e_feedrate;

                config.set_key_value("max_layer_z", new ConfigOptionFloat(gcodegen.m_max_layer_z));
                config.set_key_value("relative_e_axis", new ConfigOptionBool(full_config.use_relative_e_distances));
                config.set_key_value("toolchange_count", new ConfigOptionInt((int) gcodegen.m_toolchange_count));
                // BBS: fan speed is useless placeholer now, but we don't remove it to avoid
                // slicing error in old change_filament_gcode in old 3MF
                config.set_key_value("fan_speed", new ConfigOptionInt((int) 0));
                config.set_key_value("old_retract_length", new ConfigOptionFloat(old_retract_length));
                config.set_key_value("new_retract_length", new ConfigOptionFloat(new_retract_length));
                config.set_key_value("old_retract_length_toolchange", new ConfigOptionFloat(old_retract_length_toolchange));
                config.set_key_value("new_retract_length_toolchange", new ConfigOptionFloat(new_retract_length_toolchange));
                config.set_key_value("old_filament_temp", new ConfigOptionInt(old_filament_temp));
                config.set_key_value("new_filament_temp", new ConfigOptionInt(new_filament_temp));
                config.set_key_value("x_after_toolchange", new ConfigOptionFloat(start_pos(0)));
                config.set_key_value("y_after_toolchange", new ConfigOptionFloat(start_pos(1)));
                config.set_key_value("z_after_toolchange", new ConfigOptionFloat(nozzle_pos(2)));
                config.set_key_value("first_flush_volume", new ConfigOptionFloat(purge_length / 2.f));
                config.set_key_value("second_flush_volume", new ConfigOptionFloat(purge_length / 2.f));
                config.set_key_value("old_filament_e_feedrate", new ConfigOptionInt(old_filament_e_feedrate));
                config.set_key_value("new_filament_e_feedrate", new ConfigOptionInt(new_filament_e_feedrate));
                config.set_key_value("travel_point_1_x", new ConfigOptionFloat(float(travel_point_1.x())));
                config.set_key_value("travel_point_1_y", new ConfigOptionFloat(float(travel_point_1.y())));
                config.set_key_value("travel_point_2_x", new ConfigOptionFloat(float(travel_point_2.x())));
                config.set_key_value("travel_point_2_y", new ConfigOptionFloat(float(travel_point_2.y())));
                config.set_key_value("travel_point_3_x", new ConfigOptionFloat(float(travel_point_3.x())));
                config.set_key_value("travel_point_3_y", new ConfigOptionFloat(float(travel_point_3.y())));

                config.set_key_value("flush_length", new ConfigOptionFloat(purge_length));

                int   flush_count = std::min(g_max_flush_count, (int) std::round(purge_volume / g_purge_volume_one_time));
                float flush_unit  = purge_length / flush_count;
                int   flush_idx   = 0;
                for (; flush_idx < flush_count; flush_idx++) {
                    char key_value[64] = {0};
                    snprintf(key_value, sizeof(key_value), "flush_length_%d", flush_idx + 1);
                    config.set_key_value(key_value, new ConfigOptionFloat(flush_unit));
                }

                for (; flush_idx < g_max_flush_count; flush_idx++) {
                    char key_value[64] = {0};
                    snprintf(key_value, sizeof(key_value), "flush_length_%d", flush_idx + 1);
                    config.set_key_value(key_value, new ConfigOptionFloat(0.f));
                }
            }
            toolchange_gcode_str = gcodegen.placeholder_parser_process("change_filament_gcode", change_filament_gcode, new_extruder_id,
                                                                       &config);
            check_add_eol(toolchange_gcode_str);

            // retract before toolchange
            toolchange_gcode_str = toolchange_retract_str + toolchange_gcode_str;
            // BBS
            {
                // BBS: current position and fan_speed is unclear after interting change_filament_gcode
                check_add_eol(toolchange_gcode_str);
                toolchange_gcode_str += ";_FORCE_RESUME_FAN_SPEED\n";
                gcodegen.writer().set_current_position_clear(false);
                // BBS: check whether custom gcode changes the z position. Update if changed
                double temp_z_after_tool_change;
                if (GCodeProcessor::get_last_z_from_gcode(toolchange_gcode_str, temp_z_after_tool_change)) {
                    Vec3d pos = gcodegen.writer().get_position();
                    pos(2)    = temp_z_after_tool_change;
                    gcodegen.writer().set_position(pos);
                }
            }

            // move to start_pos for wiping after toolchange
            std::string start_pos_str;
            start_pos_str = gcodegen.travel_to(wipe_tower_point_to_object_point(gcodegen, start_pos + plate_origin_2d), erMixed,
                                               "Move to start pos");
            check_add_eol(start_pos_str);
            toolchange_gcode_str += start_pos_str;

            // unretract before wiping
            toolchange_gcode_str += gcodegen.unretract();
            check_add_eol(toolchange_gcode_str);
        }

        std::string toolchange_command;
        if (tcr.priming || (new_extruder_id >= 0 && gcodegen.writer().need_toolchange(new_extruder_id)))
            toolchange_command = gcodegen.writer().toolchange(new_extruder_id);
        if (!custom_gcode_changes_tool(toolchange_gcode_str, gcodegen.writer().toolchange_prefix(), new_extruder_id))
            toolchange_gcode_str += toolchange_command;
        else {
            // We have informed the m_writer about the current extruder_id, we can ignore the generated G-code.
        }

        gcodegen.placeholder_parser().set("current_extruder", new_extruder_id);
        gcodegen.placeholder_parser().set("retraction_distance_when_cut", gcodegen.m_config.retraction_distances_when_cut.get_at(new_extruder_id));
        gcodegen.placeholder_parser().set("long_retraction_when_cut", gcodegen.m_config.long_retractions_when_cut.get_at(new_extruder_id));

        // Process the start filament gcode.
        std::string        start_filament_gcode_str;
        const std::string &filament_start_gcode = gcodegen.config().filament_start_gcode.get_at(new_extruder_id);
        if (!filament_start_gcode.empty()) {
            // Process the filament_start_gcode for the active filament only.
            DynamicConfig config;
            config.set_key_value("filament_extruder_id", new ConfigOptionInt(new_extruder_id));
            start_filament_gcode_str = gcodegen.placeholder_parser_process("filament_start_gcode", filament_start_gcode, new_extruder_id,
                                                                           &config);
            check_add_eol(start_filament_gcode_str);
        }

        // Insert the end filament, toolchange, and start filament gcode into the generated gcode.
        DynamicConfig config;
        config.set_key_value("filament_end_gcode", new ConfigOptionString(end_filament_gcode_str));
        config.set_key_value("change_filament_gcode", new ConfigOptionString(toolchange_gcode_str));
        config.set_key_value("filament_start_gcode", new ConfigOptionString(start_filament_gcode_str));
        std::string tcr_gcode,
            tcr_escaped_gcode = gcodegen.placeholder_parser_process("tcr_rotated_gcode", tcr_rotated_gcode, new_extruder_id, &config);
        unescape_string_cstyle(tcr_escaped_gcode, tcr_gcode);
        gcode += tcr_gcode;
        check_add_eol(toolchange_gcode_str);

        // SoftFever: set new PA for new filament
        if (gcodegen.config().enable_pressure_advance.get_at(new_extruder_id)) {
            gcode += gcodegen.writer().set_pressure_advance(gcodegen.config().pressure_advance.get_at(new_extruder_id));
            // Orca: Adaptive PA
            // Reset Adaptive PA processor last PA value
            gcodegen.m_pa_processor->resetPreviousPA(gcodegen.config().pressure_advance.get_at(new_extruder_id));
        }

        // A phony move to the end position at the wipe tower.
        gcodegen.writer().travel_to_xy((end_pos + plate_origin_2d).cast<double>());
        gcodegen.set_last_pos(wipe_tower_point_to_object_point(gcodegen, end_pos + plate_origin_2d));
        if (!is_approx(z, current_z)) {
            gcode += gcodegen.writer().retract();
            gcode += gcodegen.writer().travel_to_z(current_z, "Travel back up to the topmost object layer.");
            gcode += gcodegen.writer().unretract();
        }

        else {
            // Prepare a future wipe.
            gcodegen.m_wipe.reset_path();
            for (const Vec2f &wipe_pt : tcr.wipe_path)
                gcodegen.m_wipe.path.points.emplace_back(wipe_tower_point_to_object_point(gcodegen, transform_wt_pt(wipe_pt)));
        }

        // Let the planner know we are traveling between objects.
        gcodegen.m_avoid_crossing_perimeters.use_external_mp_once();
        return gcode;
    }

    std::string WipeTowerIntegration::append_tcr2(GCode                             &gcodegen,
                                                  const WipeTower::ToolChangeResult &tcr,
                                                  int                                new_extruder_id,
                                                  double                             z) const
    {
        if (new_extruder_id != -1 && new_extruder_id != tcr.new_tool)
            throw Slic3r::InvalidArgument("Error: WipeTowerIntegration::append_tcr was asked to do a toolchange it didn't expect.");

        std::string gcode;

        // Toolchangeresult.gcode assumes the wipe tower corner is at the origin (except for priming lines)
        // We want to rotate and shift all extrusions (gcode postprocessing) and starting and ending position
        float alpha = m_wipe_tower_rotation / 180.f * float(M_PI);

        auto transform_wt_pt = [&alpha, this](const Vec2f &pt) -> Vec2f {
            Vec2f out = Eigen::Rotation2Df(alpha) * pt;
            out += m_wipe_tower_pos;
            return out;
        };

        Vec2f start_pos = tcr.start_pos;
        Vec2f end_pos   = tcr.end_pos;
        if (!tcr.priming) {
            start_pos = transform_wt_pt(start_pos);
            end_pos   = transform_wt_pt(end_pos);
        }

        Vec2f wipe_tower_offset   = tcr.priming ? Vec2f::Zero() : m_wipe_tower_pos;
        float wipe_tower_rotation = tcr.priming ? 0.f : alpha;
        Vec2f plate_origin_2d(m_plate_origin(0), m_plate_origin(1));


        std::string tcr_rotated_gcode = post_process_wipe_tower_moves(tcr, wipe_tower_offset, wipe_tower_rotation);

        gcode += gcodegen.writer().unlift(); // Make sure there is no z-hop (in most cases, there isn't).

        double current_z = gcodegen.writer().get_position().z();


        if (z == -1.) // in case no specific z was provided, print at current_z pos
            z = current_z;

        const bool needs_toolchange = gcodegen.writer().need_toolchange(new_extruder_id);
        const bool will_go_down     = !is_approx(z, current_z);
        const bool is_ramming       = (gcodegen.config().single_extruder_multi_material) ||
                                (!gcodegen.config().single_extruder_multi_material &&
                                 gcodegen.config().filament_multitool_ramming.get_at(tcr.initial_tool));
        const bool should_travel_to_tower = !tcr.priming && (tcr.force_travel     // wipe tower says so
                                                             || !needs_toolchange // this is just finishing the tower with no toolchange
                                                             || will_go_down // Make sure to move to prime tower before moving down
                                                             || is_ramming);

        if (should_travel_to_tower || gcodegen.m_need_change_layer_lift_z) {
            // FIXME: It would be better if the wipe tower set the force_travel flag for all toolchanges,
            // then we could simplify the condition and make it more readable.
            gcode += gcodegen.retract();
            gcodegen.m_avoid_crossing_perimeters.use_external_mp_once();
            gcode += gcodegen.travel_to(wipe_tower_point_to_object_point(gcodegen, start_pos + plate_origin_2d), erMixed, "Travel to a Wipe Tower");
            gcode += gcodegen.unretract();
        } else {
            // When this is multiextruder printer without any ramming, we can just change
            // the tool without travelling to the tower.
        }

        if (will_go_down) {
            gcode += gcodegen.writer().retract();
            gcode += gcodegen.writer().travel_to_z(z, "Travel down to the last wipe tower layer.");
            gcode += gcodegen.writer().unretract();
        }

        std::string toolchange_gcode_str;
        std::string deretraction_str;
        if (tcr.priming || (new_extruder_id >= 0 && needs_toolchange)) {
            if (is_ramming)
                gcodegen.m_wipe.reset_path();                                           // We don't want wiping on the ramming lines.
            toolchange_gcode_str = gcodegen.set_extruder(new_extruder_id, tcr.print_z); // TODO: toolchange_z vs print_z
            if (gcodegen.config().enable_prime_tower) {
                deretraction_str += gcodegen.writer().travel_to_z(z, "Force restore layer Z", true);
                Vec3d position{gcodegen.writer().get_position()};
                position.z() = z;
                gcodegen.writer().set_position(position);
                deretraction_str += gcodegen.unretract();
            }
        }

        // Insert the toolchange and deretraction gcode into the generated gcode.

        DynamicConfig config;
        config.set_key_value("change_filament_gcode", new ConfigOptionString(toolchange_gcode_str));
        config.set_key_value("deretraction_from_wipe_tower_generator", new ConfigOptionString(deretraction_str));
        config.set_key_value("layer_num", new ConfigOptionInt(gcodegen.m_layer_index));
        config.set_key_value("layer_z", new ConfigOptionFloat(tcr.print_z));
        config.set_key_value("toolchange_z", new ConfigOptionFloat(z));

        std::string tcr_gcode,
            tcr_escaped_gcode = gcodegen.placeholder_parser_process("tcr_rotated_gcode", tcr_rotated_gcode, new_extruder_id, &config);
        unescape_string_cstyle(tcr_escaped_gcode, tcr_gcode);
        gcode += tcr_gcode;
        check_add_eol(toolchange_gcode_str);

        // SoftFever: set new PA for new filament
        if (new_extruder_id != -1 && gcodegen.config().enable_pressure_advance.get_at(new_extruder_id)) {
            gcode += gcodegen.writer().set_pressure_advance(gcodegen.config().pressure_advance.get_at(new_extruder_id));
            // Orca: Adaptive PA
            // Reset Adaptive PA processor last PA value
            gcodegen.m_pa_processor->resetPreviousPA(gcodegen.config().pressure_advance.get_at(new_extruder_id));
        }

        // A phony move to the end position at the wipe tower.
        gcodegen.writer().travel_to_xy((end_pos + plate_origin_2d).cast<double>());
        gcodegen.set_last_pos(wipe_tower_point_to_object_point(gcodegen, end_pos + plate_origin_2d));
        if (!is_approx(z, current_z)) {
            gcode += gcodegen.writer().retract();
            gcode += gcodegen.writer().travel_to_z(current_z, "Travel back up to the topmost object layer.");
            gcode += gcodegen.writer().unretract();
        }

        else {
            // Prepare a future wipe.
            gcodegen.m_wipe.reset_path();
            for (const Vec2f &wipe_pt : tcr.wipe_path)
                gcodegen.m_wipe.path.points.emplace_back(wipe_tower_point_to_object_point(gcodegen, transform_wt_pt(wipe_pt)));
        }

        // Let the planner know we are traveling between objects.
        gcodegen.m_avoid_crossing_perimeters.use_external_mp_once();
        return gcode;
    }

    // This function postprocesses gcode_original, rotates and moves all G1 extrusions and returns resulting gcode
    // Starting position has to be supplied explicitely (otherwise it would fail in case first G1 command only contained one coordinate)
    std::string WipeTowerIntegration::post_process_wipe_tower_moves(const WipeTower::ToolChangeResult& tcr, const Vec2f& translation, float angle) const
    {
        Vec2f extruder_offset;
        if (m_single_extruder_multi_material)
            extruder_offset = m_extruder_offsets[0].cast<float>();
        else
            extruder_offset = m_extruder_offsets[tcr.initial_tool].cast<float>();

        std::istringstream gcode_str(tcr.gcode);
        std::string gcode_out;
        std::string line;
        Vec2f pos = tcr.start_pos;
        auto  trans_pos = [wt_rot = Eigen::Rotation2Df(angle), &translation](const Vec2f& p) -> Vec2f { return wt_rot * p + translation; };
        Vec2f transformed_pos = trans_pos(pos);
        Vec2f old_pos(-1000.1f, -1000.1f);

        while (gcode_str) {
            std::getline(gcode_str, line);  // we read the gcode line by line

            // All G1 commands should be translated and rotated. X and Y coords are
            // only pushed to the output when they differ from last time.
            // WT generator can override this by appending the never_skip_tag
            if (line.find("G1 ") == 0 || line.find("G2 ") == 0 || line.find("G3 ") == 0) {
                std::string cur_gcode_start = line.find("G1 ") == 0 ? "G1 " : (line.find("G2 ") == 0 ? "G2 " : "G3 ");
                bool        never_skip      = false;
                auto        it              = line.find(WipeTower::never_skip_tag());
                if (it != std::string::npos) {
                    // remove the tag and remember we saw it
                    never_skip = true;
                    line.erase(it, it + WipeTower::never_skip_tag().size());
                }
                std::ostringstream line_out;
                std::istringstream line_str(line);
                line_str >> std::noskipws; // don't skip whitespace
                char ch = 0;
                while (line_str >> ch) {
                    if (ch == 'X' || ch == 'Y')
                        line_str >> (ch == 'X' ? pos.x() : pos.y());
                    else
                        line_out << ch;
                }

                transformed_pos = trans_pos(pos);

                if (transformed_pos != old_pos || never_skip) {
                    line = line_out.str();
                    std::ostringstream oss;
                    oss << std::fixed << std::setprecision(3) << cur_gcode_start;
                    if (transformed_pos.x() != old_pos.x() || never_skip)
                        oss << " X" << transformed_pos.x() - extruder_offset.x();
                    if (transformed_pos.y() != old_pos.y() || never_skip)
                        oss << " Y" << transformed_pos.y() - extruder_offset.y();
                    oss << " ";
                    line.replace(line.find(cur_gcode_start), 3, oss.str());
                    old_pos = transformed_pos;
                }
            }

            gcode_out += line + "\n";

            // If this was a toolchange command, we should change current extruder offset
            if (line == "[change_filament_gcode]") {
                // BBS
                if (!m_single_extruder_multi_material) {
                    extruder_offset = m_extruder_offsets[tcr.new_tool].cast<float>();

                    // If the extruder offset changed, add an extra move so everything is continuous
                    if (extruder_offset != m_extruder_offsets[tcr.initial_tool].cast<float>()) {
                        std::ostringstream oss;
                        oss << std::fixed << std::setprecision(3)
                            << "G1 X" << transformed_pos.x() - extruder_offset.x()
                            << " Y" << transformed_pos.y() - extruder_offset.y()
                            << "\n";
                        gcode_out += oss.str();
                    }
                }
            }
        }
        return gcode_out;
    }

    std::string WipeTowerIntegration::prime(GCode &gcodegen)
    {
        std::string gcode;
        {
            for (const WipeTower::ToolChangeResult &tcr : m_priming) {
                if (!tcr.extrusions.empty())
                    gcode += append_tcr2(gcodegen, tcr, tcr.new_tool);
            }
        }
        return gcode;
    }

    std::string WipeTowerIntegration::tool_change(GCode &gcodegen, int extruder_id, bool finish_layer)
    {
        std::string gcode;

        assert(m_layer_idx >= 0);
        if (m_layer_idx >= (int) m_tool_changes.size())
            return gcode;
        if (gcodegen.writer().need_toolchange(extruder_id) || finish_layer) {
            if (m_layer_idx < (int) m_tool_changes.size()) {
                if (!(size_t(m_tool_change_idx) < m_tool_changes[m_layer_idx].size()))
                    throw Slic3r::RuntimeError("Wipe tower generation failed, possibly due to empty first layer.");

                // Calculate where the wipe tower layer will be printed. -1 means that print z will not change,
                // resulting in a wipe tower with sparse layers.
                double wipe_tower_z  = -1;
                bool   ignore_sparse = false;
                if (gcodegen.config().wipe_tower_no_sparse_layers.value) {
                    wipe_tower_z  = m_last_wipe_tower_print_z;
                    ignore_sparse = (m_tool_changes[m_layer_idx].size() == 1 &&
                                     m_tool_changes[m_layer_idx].front().initial_tool == m_tool_changes[m_layer_idx].front().new_tool &&
                                     m_layer_idx != 0);
                    if (m_tool_change_idx == 0 && !ignore_sparse)
                    wipe_tower_z = m_last_wipe_tower_print_z + m_tool_changes[m_layer_idx].front().layer_height;
                }

                if (!ignore_sparse) {
                    gcode += append_tcr2(gcodegen, m_tool_changes[m_layer_idx][m_tool_change_idx++], extruder_id, wipe_tower_z);
                    m_last_wipe_tower_print_z = wipe_tower_z;
                }
            }
        } else {
            // Calculate where the wipe tower layer will be printed. -1 means that print z will not change,
            // resulting in a wipe tower with sparse layers.
            double wipe_tower_z  = -1;
            bool   ignore_sparse = false;
            if (gcodegen.config().wipe_tower_no_sparse_layers.value) {
                wipe_tower_z  = m_last_wipe_tower_print_z;
                ignore_sparse = (m_tool_changes[m_layer_idx].size() == 1 &&
                                 m_tool_changes[m_layer_idx].front().initial_tool == m_tool_changes[m_layer_idx].front().new_tool);
                if (m_tool_change_idx == 0 && !ignore_sparse)
                    wipe_tower_z = m_last_wipe_tower_print_z + m_tool_changes[m_layer_idx].front().layer_height;
            }

            if (m_enable_timelapse_print && m_is_first_print) {
                gcode += append_tcr(gcodegen, m_tool_changes[m_layer_idx][0], m_tool_changes[m_layer_idx][0].new_tool, wipe_tower_z);
                m_tool_change_idx++;
                m_is_first_print = false;
            }

            if (gcodegen.writer().need_toolchange(extruder_id) || finish_layer) {
                if (!(size_t(m_tool_change_idx) < m_tool_changes[m_layer_idx].size()))
                    throw Slic3r::RuntimeError("Wipe tower generation failed, possibly due to empty first layer.");

                if (!ignore_sparse) {
                    gcode += append_tcr(gcodegen, m_tool_changes[m_layer_idx][m_tool_change_idx++], extruder_id, wipe_tower_z);
                    m_last_wipe_tower_print_z = wipe_tower_z;
                }
            }
        }

        return gcode;
    }

    bool WipeTowerIntegration::is_empty_wipe_tower_gcode(GCode &gcodegen, int extruder_id, bool finish_layer)
    {
        assert(m_layer_idx >= 0);
        if (m_layer_idx >= (int) m_tool_changes.size())
            return true;

        bool   ignore_sparse = false;
        if (gcodegen.config().wipe_tower_no_sparse_layers.value) {
            ignore_sparse = (m_tool_changes[m_layer_idx].size() == 1 && m_tool_changes[m_layer_idx].front().initial_tool == m_tool_changes[m_layer_idx].front().new_tool);
        }

        if (m_enable_timelapse_print && m_is_first_print) {
            return false;
        }

        if (gcodegen.writer().need_toolchange(extruder_id) || finish_layer) {
            if (!(size_t(m_tool_change_idx) < m_tool_changes[m_layer_idx].size()))
                throw Slic3r::RuntimeError("Wipe tower generation failed, possibly due to empty first layer.");

            if (!ignore_sparse) {
                return false;
            }
        }

        return true;
    }

    // Print is finished. Now it remains to unload the filament safely with ramming over the wipe tower.
    std::string WipeTowerIntegration::finalize(GCode &gcodegen)
    {
        std::string gcode;
        {
            if (std::abs(gcodegen.writer().get_position().z() - m_final_purge.print_z) > EPSILON)
                gcode += gcodegen.change_layer(m_final_purge.print_z);
            gcode += append_tcr2(gcodegen, m_final_purge, -1);
        }

        return gcode;
    }

    const std::vector<std::string> ColorPrintColors::Colors = { "#C0392B", "#E67E22", "#F1C40F", "#27AE60", "#1ABC9C", "#2980B9", "#9B59B6" };

#define EXTRUDER_CONFIG(OPT) m_config.OPT.get_at(m_writer.extruder()->id())

void GCode::PlaceholderParserIntegration::reset()
{
    this->failed_templates.clear();
    this->output_config.clear();
    this->opt_position = nullptr;
    this->opt_zhop      = nullptr;
    this->opt_e_position = nullptr;
    this->opt_e_retracted = nullptr;
    this->opt_e_restart_extra = nullptr;
    this->opt_extruded_volume = nullptr;
    this->opt_extruded_weight = nullptr;
    this->opt_extruded_volume_total = nullptr;
    this->opt_extruded_weight_total = nullptr;
    this->num_extruders = 0;
    this->position.clear();
    this->e_position.clear();
    this->e_retracted.clear();
    this->e_restart_extra.clear();
}

void GCode::PlaceholderParserIntegration::init(const GCodeWriter &writer)
{
    this->reset();
    const std::vector<Extruder> &extruders = writer.extruders();
    if (! extruders.empty()) {
        this->num_extruders = extruders.back().id() + 1;
        this->e_retracted.assign(MAXIMUM_EXTRUDER_NUMBER, 0);
        this->e_restart_extra.assign(MAXIMUM_EXTRUDER_NUMBER, 0);
        this->opt_e_retracted = new ConfigOptionFloats(e_retracted);
        this->opt_e_restart_extra = new ConfigOptionFloats(e_restart_extra);
        this->output_config.set_key_value("e_retracted", this->opt_e_retracted);
        this->output_config.set_key_value("e_restart_extra", this->opt_e_restart_extra);
        if (! writer.config.use_relative_e_distances) {
            e_position.assign(MAXIMUM_EXTRUDER_NUMBER, 0);
            opt_e_position = new ConfigOptionFloats(e_position);
            this->output_config.set_key_value("e_position", opt_e_position);
        }
    }
    this->opt_extruded_volume = new ConfigOptionFloats(this->num_extruders, 0.f);
    this->opt_extruded_weight = new ConfigOptionFloats(this->num_extruders, 0.f);
    this->opt_extruded_volume_total = new ConfigOptionFloat(0.f);
    this->opt_extruded_weight_total = new ConfigOptionFloat(0.f);
    this->parser.set("extruded_volume", this->opt_extruded_volume);
    this->parser.set("extruded_weight", this->opt_extruded_weight);
    this->parser.set("extruded_volume_total", this->opt_extruded_volume_total);
    this->parser.set("extruded_weight_total", this->opt_extruded_weight_total);

    // Reserve buffer for current position.
    this->position.assign(3, 0);
    this->opt_position = new ConfigOptionFloats(this->position);
    this->output_config.set_key_value("position", this->opt_position);
    // Store zhop variable into the parser itself, it is a read-only variable to the script.
    this->opt_zhop = new ConfigOptionFloat(writer.get_zhop());
    this->parser.set("zhop", this->opt_zhop);
}

void GCode::PlaceholderParserIntegration::update_from_gcodewriter(const GCodeWriter &writer)
{
    memcpy(this->position.data(), writer.get_position().data(), sizeof(double) * 3);
    this->opt_position->values = this->position;
    this->opt_zhop->value = writer.get_zhop();

    if (this->num_extruders > 0) {
        const std::vector<Extruder> &extruders = writer.extruders();
        assert(! extruders.empty() && num_extruders == extruders.back().id() + 1);
        this->e_retracted.assign(MAXIMUM_EXTRUDER_NUMBER, 0);
        this->e_restart_extra.assign(MAXIMUM_EXTRUDER_NUMBER, 0);
        this->opt_extruded_volume->values.assign(num_extruders, 0);
        this->opt_extruded_weight->values.assign(num_extruders, 0);
        double total_volume = 0.;
        double total_weight = 0.;
        for (const Extruder &e : extruders) {
            this->e_retracted[e.id()]     = e.retracted();
            this->e_restart_extra[e.id()] = e.restart_extra();
            double v = e.extruded_volume();
            double w = v * e.filament_density() * 0.001;
            this->opt_extruded_volume->values[e.id()] = v;
            this->opt_extruded_weight->values[e.id()] = w;
            total_volume += v;
            total_weight += w;
        }
        opt_extruded_volume_total->value = total_volume;
        opt_extruded_weight_total->value = total_weight;
        opt_e_retracted->values = this->e_retracted;
        opt_e_restart_extra->values = this->e_restart_extra;
        if (! writer.config.use_relative_e_distances) {
            this->e_position.assign(MAXIMUM_EXTRUDER_NUMBER, 0);
            for (const Extruder &e : extruders)
                this->e_position[e.id()] = e.position();
            this->opt_e_position->values = this->e_position;
        }
    }
}

// Throw if any of the output vector variables were resized by the script.
void GCode::PlaceholderParserIntegration::validate_output_vector_variables()
{
    if (this->opt_position->values.size() != 3)
        throw Slic3r::RuntimeError("\"position\" output variable must not be resized by the script.");
    if (this->num_extruders > 0) {
        if (this->opt_e_position && this->opt_e_position->values.size() != MAXIMUM_EXTRUDER_NUMBER)
            throw Slic3r::RuntimeError("\"e_position\" output variable must not be resized by the script.");
        if (this->opt_e_retracted->values.size() != MAXIMUM_EXTRUDER_NUMBER)
            throw Slic3r::RuntimeError("\"e_retracted\" output variable must not be resized by the script.");
        if (this->opt_e_restart_extra->values.size() != MAXIMUM_EXTRUDER_NUMBER)
            throw Slic3r::RuntimeError("\"e_restart_extra\" output variable must not be resized by the script.");
    }
}

// Collect pairs of object_layer + support_layer sorted by print_z.
// object_layer & support_layer are considered to be on the same print_z, if they are not further than EPSILON.
std::vector<GCode::LayerToPrint> GCode::collect_layers_to_print(const PrintObject& object)
{
    std::vector<GCode::LayerToPrint> layers_to_print;
    layers_to_print.reserve(object.layers().size() + object.support_layers().size());

    /*
    // Calculate a minimum support layer height as a minimum over all extruders, but not smaller than 10um.
    // This is the same logic as in support generator.
    //FIXME should we use the printing extruders instead?
    double gap_over_supports = object.config().support_top_z_distance;
    // FIXME should we test object.config().support_material_synchronize_layers ? Currently the support layers are synchronized with object layers iff soluble supports.
    assert(!object.has_support() || gap_over_supports != 0. || object.config().support_material_synchronize_layers);
    if (gap_over_supports != 0.) {
        gap_over_supports = std::max(0., gap_over_supports);
        // Not a soluble support,
        double support_layer_height_min = 1000000.;
        for (auto lh : object.print()->config().min_layer_height.values)
            support_layer_height_min = std::min(support_layer_height_min, std::max(0.01, lh));
        gap_over_supports += support_layer_height_min;
    }*/

    std::vector<std::pair<double, double>> warning_ranges;

    // Pair the object layers with the support layers by z.
    size_t idx_object_layer = 0;
    size_t idx_support_layer = 0;
    const LayerToPrint* last_extrusion_layer = nullptr;
    while (idx_object_layer < object.layers().size() || idx_support_layer < object.support_layers().size()) {
        LayerToPrint layer_to_print;
        double print_z_min = std::numeric_limits<double>::max();
        if (idx_object_layer < object.layers().size()) {
            layer_to_print.object_layer = object.layers()[idx_object_layer++];
            print_z_min = std::min(print_z_min, layer_to_print.object_layer->print_z);
        }

        if (idx_support_layer < object.support_layers().size()) {
            layer_to_print.support_layer = object.support_layers()[idx_support_layer++];
            print_z_min = std::min(print_z_min, layer_to_print.support_layer->print_z);
        }

        if (layer_to_print.object_layer && layer_to_print.object_layer->print_z > print_z_min + EPSILON) {
            layer_to_print.object_layer = nullptr;
            --idx_object_layer;
        }

        if (layer_to_print.support_layer && layer_to_print.support_layer->print_z > print_z_min + EPSILON) {
            layer_to_print.support_layer = nullptr;
            --idx_support_layer;
        }

        layer_to_print.original_object = &object;
        layers_to_print.push_back(layer_to_print);

        bool has_extrusions = (layer_to_print.object_layer && layer_to_print.object_layer->has_extrusions())
            || (layer_to_print.support_layer && layer_to_print.support_layer->has_extrusions());

        // Check that there are extrusions on the very first layer. The case with empty
        // first layer may result in skirt/brim in the air and maybe other issues.
        if (layers_to_print.size() == 1u) {
            if (!has_extrusions)
                throw Slic3r::SlicingError(_(L("One object has empty initial layer and can't be printed. Please Cut the bottom or enable supports.")), object.id().id);
        }

        // In case there are extrusions on this layer, check there is a layer to lay it on.
        if ((layer_to_print.object_layer && layer_to_print.object_layer->has_extrusions())
            // Allow empty support layers, as the support generator may produce no extrusions for non-empty support regions.
            || (layer_to_print.support_layer /* && layer_to_print.support_layer->has_extrusions() */)) {
            double top_cd = object.config().support_top_z_distance;
            double bottom_cd = object.config().support_bottom_z_distance == 0. ? top_cd : object.config().support_bottom_z_distance;
            //if (!object.print()->config().independent_support_layer_height)
            { // the actual support gap may be larger than the configured one due to rounding to layer height for organic support, regardless of independent support layer height
                top_cd    = std::ceil(top_cd / object.config().layer_height) * object.config().layer_height;
                bottom_cd = std::ceil(bottom_cd / object.config().layer_height) * object.config().layer_height;
            }
            double extra_gap = (layer_to_print.support_layer ? bottom_cd : top_cd);

            // raft contact distance should not trigger any warning
            if (last_extrusion_layer && last_extrusion_layer->support_layer) {
                double raft_gap = object.config().raft_contact_distance.value;
                //if (!object.print()->config().independent_support_layer_height)
                {
                    raft_gap = std::ceil(raft_gap / object.config().layer_height) * object.config().layer_height;
                }
                extra_gap = std::max(extra_gap, object.config().raft_contact_distance.value);
            }
            double maximal_print_z = (last_extrusion_layer ? last_extrusion_layer->print_z() : 0.)
                + layer_to_print.layer()->height
                + std::max(0., extra_gap);
            // Negative support_contact_z is not taken into account, it can result in false positives in cases

            if (has_extrusions && layer_to_print.print_z() > maximal_print_z + 2. * EPSILON)
                warning_ranges.emplace_back(std::make_pair((last_extrusion_layer ? last_extrusion_layer->print_z() : 0.), layers_to_print.back().print_z()));
        }
        // Remember last layer with extrusions.
        if (has_extrusions)
            last_extrusion_layer = &layers_to_print.back();
    }

    if (! warning_ranges.empty()) {
        std::string warning;
        size_t i = 0;
        for (i = 0; i < std::min(warning_ranges.size(), size_t(5)); ++i)
            warning += Slic3r::format(_(L("Object can't be printed for empty layer between %1% and %2%.")),
                                      warning_ranges[i].first, warning_ranges[i].second) + "\n";
        warning += Slic3r::format(_(L("Object: %1%")), object.model_object()->name) + "\n"
            + _(L("Maybe parts of the object at these height are too thin, or the object has faulty mesh"));

        const_cast<Print*>(object.print())->active_step_add_warning(
            PrintStateBase::WarningLevel::CRITICAL, warning, PrintStateBase::SlicingEmptyGcodeLayers);
    }

    return layers_to_print;
}

// Prepare for non-sequential printing of multiple objects: Support resp. object layers with nearly identical print_z
// will be printed for  all objects at once.
// Return a list of <print_z, per object LayerToPrint> items.
std::vector<std::pair<coordf_t, std::vector<GCode::LayerToPrint>>> GCode::collect_layers_to_print(const Print& print)
{
    struct OrderingItem {
        coordf_t    print_z;
        size_t      object_idx;
        size_t      layer_idx;
    };

    std::vector<std::vector<LayerToPrint>>  per_object(print.objects().size(), std::vector<LayerToPrint>());
    std::vector<OrderingItem>               ordering;

    std::vector<Slic3r::SlicingError> errors;

    for (size_t i = 0; i < print.objects().size(); ++i) {
        try {
            per_object[i] = collect_layers_to_print(*print.objects()[i]);
        } catch (const Slic3r::SlicingError &e) {
            errors.push_back(e);
            continue;
        }
        OrderingItem ordering_item;
        ordering_item.object_idx = i;
        ordering.reserve(ordering.size() + per_object[i].size());
        const LayerToPrint& front = per_object[i].front();
        for (const LayerToPrint& ltp : per_object[i]) {
            ordering_item.print_z = ltp.print_z();
            ordering_item.layer_idx = &ltp - &front;
            ordering.emplace_back(ordering_item);
        }
    }

    if (!errors.empty()) { throw Slic3r::SlicingErrors(errors); }

    std::sort(ordering.begin(), ordering.end(), [](const OrderingItem& oi1, const OrderingItem& oi2) { return oi1.print_z < oi2.print_z; });

    std::vector<std::pair<coordf_t, std::vector<LayerToPrint>>> layers_to_print;

    // Merge numerically very close Z values.
    for (size_t i = 0; i < ordering.size();) {
        // Find the last layer with roughly the same print_z.
        size_t j = i + 1;
        coordf_t zmax = ordering[i].print_z + EPSILON;
        for (; j < ordering.size() && ordering[j].print_z <= zmax; ++j);
        // Merge into layers_to_print.
        std::pair<coordf_t, std::vector<LayerToPrint>> merged;
        // Assign an average print_z to the set of layers with nearly equal print_z.
        merged.first = 0.5 * (ordering[i].print_z + ordering[j - 1].print_z);
        merged.second.assign(print.objects().size(), LayerToPrint());
        for (; i < j; ++i) {
            const OrderingItem& oi = ordering[i];
            assert(merged.second[oi.object_idx].layer() == nullptr);
            merged.second[oi.object_idx] = std::move(per_object[oi.object_idx][oi.layer_idx]);
        }
        layers_to_print.emplace_back(std::move(merged));
    }

    return layers_to_print;
}

// free functions called by GCode::do_export()
namespace DoExport {
//    static void update_print_estimated_times_stats(const GCodeProcessor& processor, PrintStatistics& print_statistics)
//    {
//        const GCodeProcessorResult& result = processor.get_result();
//        print_statistics.estimated_normal_print_time = get_time_dhms(result.print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time);
//        print_statistics.estimated_silent_print_time = processor.is_stealth_time_estimator_enabled() ?
//            get_time_dhms(result.print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Stealth)].time) : "N/A";
//    }

    static void update_print_estimated_stats(const GCodeProcessor& processor, const std::vector<Extruder>& extruders, PrintStatistics& print_statistics, const PrintConfig& config)
    {
        const GCodeProcessorResult& result = processor.get_result();
        double normal_print_time = result.print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time;
        print_statistics.estimated_normal_print_time = get_time_dhms(normal_print_time);
        print_statistics.estimated_silent_print_time = processor.is_stealth_time_estimator_enabled() ?
            get_time_dhms(result.print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Stealth)].time) : "N/A";

        // update filament statictics
        double total_extruded_volume = 0.0;
        double total_used_filament   = 0.0;
        double total_weight          = 0.0;
        double total_cost            = 0.0;

        for (auto volume : result.print_statistics.total_volumes_per_extruder) {
            total_extruded_volume += volume.second;

            size_t extruder_id = volume.first;
            auto extruder = std::find_if(extruders.begin(), extruders.end(), [extruder_id](const Extruder& extr) {return extr.id() == extruder_id; });
            if (extruder == extruders.end())
                continue;

            double s = PI * sqr(0.5* extruder->filament_diameter());
            double weight = volume.second * extruder->filament_density() * 0.001;
            total_used_filament += volume.second/s;
            total_weight        += weight;
            total_cost          += weight * extruder->filament_cost() * 0.001;
        }

        total_cost += config.time_cost.getFloat() * (normal_print_time/3600.0);

        print_statistics.total_extruded_volume = total_extruded_volume;
        print_statistics.total_used_filament   = total_used_filament;
        print_statistics.total_weight          = total_weight;
        print_statistics.total_cost            = total_cost;

        print_statistics.filament_stats = result.print_statistics.model_volumes_per_extruder;
    }

    // if any reserved keyword is found, returns a std::vector containing the first MAX_COUNT keywords found
    // into pairs containing:
    // first: source
    // second: keyword
    // to be shown in the warning notification
    // The returned vector is empty if no keyword has been found
    static std::vector<std::pair<std::string, std::string>> validate_custom_gcode(const Print& print) {
        static const unsigned int MAX_TAGS_COUNT = 5;
        std::vector<std::pair<std::string, std::string>> ret;

        auto check = [&ret](const std::string& source, const std::string& gcode) {
            std::vector<std::string> tags;
            if (GCodeProcessor::contains_reserved_tags(gcode, MAX_TAGS_COUNT, tags)) {
                if (!tags.empty()) {
                    size_t i = 0;
                    while (ret.size() < MAX_TAGS_COUNT && i < tags.size()) {
                        ret.push_back({ source, tags[i] });
                        ++i;
                    }
                }
            }
        };

        const GCodeConfig& config = print.config();
        check(_(L("Machine start G-code")), config.machine_start_gcode.value);
        if (ret.size() < MAX_TAGS_COUNT) check(_(L("Machine end G-code")), config.machine_end_gcode.value);
        if (ret.size() < MAX_TAGS_COUNT) check(_(L("Before layer change G-code")), config.before_layer_change_gcode.value);
        if (ret.size() < MAX_TAGS_COUNT) check(_(L("Layer change G-code")), config.layer_change_gcode.value);
        if (ret.size() < MAX_TAGS_COUNT) check(_(L("Timelapse G-code")), config.time_lapse_gcode.value);
        if (ret.size() < MAX_TAGS_COUNT) check(_(L("Change filament G-code")), config.change_filament_gcode.value);
        if (ret.size() < MAX_TAGS_COUNT) check(_(L("Printing by object G-code")), config.printing_by_object_gcode.value);
        //if (ret.size() < MAX_TAGS_COUNT) check(_(L("Color Change G-code")), config.color_change_gcode.value);
        //Orca
        if (ret.size() < MAX_TAGS_COUNT) check(_(L("Change extrusion role G-code")), config.change_extrusion_role_gcode.value);
        if (ret.size() < MAX_TAGS_COUNT) check(_(L("Pause G-code")), config.machine_pause_gcode.value);
        if (ret.size() < MAX_TAGS_COUNT) check(_(L("Template Custom G-code")), config.template_custom_gcode.value);
        if (ret.size() < MAX_TAGS_COUNT) {
            for (const std::string& value : config.filament_start_gcode.values) {
                check(_(L("Filament start G-code")), value);
                if (ret.size() == MAX_TAGS_COUNT)
                    break;
            }
        }
        if (ret.size() < MAX_TAGS_COUNT) {
            for (const std::string& value : config.filament_end_gcode.values) {
                check(_(L("Filament end G-code")), value);
                if (ret.size() == MAX_TAGS_COUNT)
                    break;
            }
        }
        //BBS: no custom_gcode_per_print_z, don't need to check
        //if (ret.size() < MAX_TAGS_COUNT) {
        //    const CustomGCode::Info& custom_gcode_per_print_z = print.model().custom_gcode_per_print_z;
        //    for (const auto& gcode : custom_gcode_per_print_z.gcodes) {
        //        check(_(L("Custom G-code")), gcode.extra);
        //        if (ret.size() == MAX_TAGS_COUNT)
        //            break;
        //    }
        //}

        return ret;
    }
} // namespace DoExport

void GCode::do_export(Print* print, const char* path, GCodeProcessorResult* result, ThumbnailsGeneratorCallback thumbnail_cb)
{
    PROFILE_CLEAR();

    // BBS
    m_curr_print = print;

    GCodeWriter::full_gcode_comment = print->config().gcode_comments;
    CNumericLocalesSetter locales_setter;

    // Does the file exist? If so, we hope that it is still valid.
    if (print->is_step_done(psGCodeExport) && boost::filesystem::exists(boost::filesystem::path(path)))
        return;

    BOOST_LOG_TRIVIAL(info) << boost::format("Will export G-code to %1% soon")%path;
    print->set_started(psGCodeExport);

    // check if any custom gcode contains keywords used by the gcode processor to
    // produce time estimation and gcode toolpaths
    std::vector<std::pair<std::string, std::string>> validation_res = DoExport::validate_custom_gcode(*print);
    if (!validation_res.empty()) {
        std::string reports;
        for (const auto& [source, keyword] : validation_res) {
            reports += source + ": \"" + keyword + "\"\n";
        }
        //print->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
        //    _(L("In the custom G-code were found reserved keywords:")) + "\n" +
        //    reports +
        //    _(L("This may cause problems in g-code visualization and printing time estimation.")));
        std::string temp = "Dangerous keywords in custom Gcode: " + reports + "\nThis may cause problems in g-code visualization and printing time estimation.";
        BOOST_LOG_TRIVIAL(warning) << temp;
    }

    BOOST_LOG_TRIVIAL(info) << "Exporting G-code..." << log_memory_info();

    // Remove the old g-code if it exists.
    boost::nowide::remove(path);

    fs::path file_path(path);
    fs::path folder = file_path.parent_path();
    if (!fs::exists(folder)) {
        fs::create_directory(folder);
        BOOST_LOG_TRIVIAL(error) << "[WARNING]: the parent path " + folder.string() +" is not there, create it!" << std::endl;
    }

    std::string path_tmp(path);
    path_tmp += ".tmp";

    m_processor.initialize(path_tmp);
    m_processor.set_print(print);
    GCodeOutputStream file(boost::nowide::fopen(path_tmp.c_str(), "wb"), m_processor);
    if (! file.is_open()) {
        BOOST_LOG_TRIVIAL(error) << std::string("G-code export to ") + path + " failed.\nCannot open the file for writing.\n" << std::endl;
        if (!fs::exists(folder)) {
            //fs::create_directory(folder);
            BOOST_LOG_TRIVIAL(error) << "the parent path " + folder.string() +" is not there!!!" << std::endl;
        }
        throw Slic3r::RuntimeError(std::string("G-code export to ") + path + " failed.\nCannot open the file for writing.\n");
    }

    try {
        this->_do_export(*print, file, thumbnail_cb);
        file.flush();
        if (file.is_error()) {
            file.close();
            boost::nowide::remove(path_tmp.c_str());
            throw Slic3r::RuntimeError(std::string("G-code export to ") + path + " failed\nIs the disk full?\n");
        }
    } catch (std::exception & /* ex */) {
        // Rethrow on any exception. std::runtime_exception and CanceledException are expected to be thrown.
        // Close and remove the file.
        file.close();
        boost::nowide::remove(path_tmp.c_str());
        throw;
    }
    file.close();

    check_placeholder_parser_failed();

#if ORCA_CHECK_GCODE_PLACEHOLDERS
    if (!m_placeholder_error_messages.empty()){
        std::ostringstream message;
        message << "Some EditGcodeDialog defs were not specified properly. Do so in PrintConfig under SlicingStatesConfigDef:" << std::endl;
        for (const auto& error : m_placeholder_error_messages) {
            message << std::endl << error.first << ": " << std::endl;
            for (const auto& str : error.second)
                message << str << ", ";
            message.seekp(-2, std::ios_base::end);
            message << std::endl;
        }
        throw Slic3r::PlaceholderParserError(message.str());
    }
#endif

    BOOST_LOG_TRIVIAL(debug) << "Start processing gcode, " << log_memory_info();
    // Post-process the G-code to update time stamps.

    m_timelapse_warning_code = 0;
    if (m_config.printer_structure.value == PrinterStructure::psI3 && m_spiral_vase) {
        m_timelapse_warning_code += 1;
    }
    if (m_config.printer_structure.value == PrinterStructure::psI3 && print->config().print_sequence == PrintSequence::ByObject) {
        m_timelapse_warning_code += (1 << 1);
    }
    m_processor.result().timelapse_warning_code = m_timelapse_warning_code;
    m_processor.result().support_traditional_timelapse = m_support_traditional_timelapse;

    bool activate_long_retraction_when_cut = false;
    for (const auto& extruder : m_writer.extruders())
        activate_long_retraction_when_cut |= (
            m_config.long_retractions_when_cut.get_at(extruder.id()) 
         && m_config.retraction_distances_when_cut.get_at(extruder.id()) > 0
            );

    m_processor.result().long_retraction_when_cut = activate_long_retraction_when_cut;
   
    {   //BBS:check bed and filament compatible
        const ConfigOptionDef *bed_type_def = print_config_def.get("curr_bed_type");
        assert(bed_type_def != nullptr);
        const t_config_enum_values *bed_type_keys_map = bed_type_def->enum_keys_map;
        const ConfigOptionInts *bed_temp_opt = m_config.option<ConfigOptionInts>(get_bed_temp_key(m_config.curr_bed_type));
        for(auto extruder_id : m_initial_layer_extruders){
            int cur_bed_temp = bed_temp_opt->get_at(extruder_id);
            if (cur_bed_temp == 0 && bed_type_keys_map != nullptr) {
                for (auto item : *bed_type_keys_map) {
                    if (item.second == m_config.curr_bed_type) {
                        m_processor.result().bed_match_result = BedMatchResult(false, item.first, extruder_id);
                        break;
                    }
                }
            }
            if (m_processor.result().bed_match_result.match == false)
                break;
        }
    }

    { GCodeSPProfile::Scope sp_prof_proc(GCodeSPProfile::phProcessor);
    m_processor.finalize(true); }
//    DoExport::update_print_estimated_times_stats(m_processor, print->m_print_statistics);
    DoExport::update_print_estimated_stats(m_processor, m_writer.extruders(), print->m_print_statistics, print->config());
    if (result != nullptr) {
        *result = std::move(m_processor.extract_result());
        // set the filename to the correct value
        result->filename = path;
    }

    //BBS: add some log for error output
    BOOST_LOG_TRIVIAL(debug) << boost::format("Finished processing gcode to %1% ") % path_tmp;

    std::error_code ret = rename_file(path_tmp, path);
    if (ret) {
        throw Slic3r::RuntimeError(
            std::string("Failed to rename the output G-code file from ") + path_tmp + " to " + path + '\n' + "error code " + ret.message() + '\n' +
            "Is " + path_tmp + " locked?" + '\n');
    }
    else {
        BOOST_LOG_TRIVIAL(info) << boost::format("rename_file from %1% to %2% successfully")% path_tmp % path;
    }

    BOOST_LOG_TRIVIAL(info) << "Exporting G-code finished" << log_memory_info();
    print->set_done(psGCodeExport);

    // Write the profiler measurements to file
    PROFILE_UPDATE();
    PROFILE_OUTPUT(debug_out_path("gcode-export-profile.txt").c_str());
}

// free functions called by GCode::_do_export()
namespace DoExport {
    static void init_gcode_processor(const PrintConfig& config, GCodeProcessor& processor, bool& silent_time_estimator_enabled)
    {
        silent_time_estimator_enabled = (config.gcode_flavor == gcfMarlinLegacy || config.gcode_flavor == gcfMarlinFirmware)
                                        && config.silent_mode;
        processor.reset();
        processor.apply_config(config);
        processor.enable_stealth_time_estimator(silent_time_estimator_enabled);
    }

#if 0
	static double autospeed_volumetric_limit(const Print &print)
	{
	    // get the minimum cross-section used in the print
	    std::vector<double> mm3_per_mm;
	    for (auto object : print.objects()) {
	        for (size_t region_id = 0; region_id < object->num_printing_regions(); ++ region_id) {
	            const PrintRegion &region = object->printing_region(region_id);
	            for (auto layer : object->layers()) {
	                const LayerRegion* layerm = layer->regions()[region_id];
	                if (region.config().get_abs_value("inner_wall_speed") == 0 ||
                        // BBS: remove small small_perimeter_speed config, and will absolutely
                        // remove related code if no other issue in the coming release.
	                    //region.config().get_abs_value("small_perimeter_speed") == 0 ||
	                    region.config().outer_wall_speed.value == 0 ||
	                    region.config().get_abs_value("bridge_speed") == 0)
	                    mm3_per_mm.push_back(layerm->perimeters.min_mm3_per_mm());
	                if (region.config().get_abs_value("sparse_infill_speed") == 0 ||
	                    region.config().get_abs_value("internal_solid_infill_speed") == 0 ||
	                    region.config().get_abs_value("top_surface_speed") == 0 ||
                        region.config().get_abs_value("bridge_speed") == 0)
                    {
                        // Minimal volumetric flow should not be calculated over ironing extrusions.
                        // Use following lambda instead of the built-it method.
                        auto min_mm3_per_mm_no_ironing = [](const ExtrusionEntityCollection& eec) -> double {
                            double min = std::numeric_limits<double>::max();
                            for (const ExtrusionEntity* ee : eec.entities)
                                if (ee->role() != erIroning)
                                    min = std::min(min, ee->min_mm3_per_mm());
                            return min;
                        };

                        mm3_per_mm.push_back(min_mm3_per_mm_no_ironing(layerm->fills));
                    }
	            }
	        }
	        if (object->config().get_abs_value("support_speed") == 0 ||
	            object->config().get_abs_value("support_interface_speed") == 0)
	            for (auto layer : object->support_layers())
	                mm3_per_mm.push_back(layer->support_fills.min_mm3_per_mm());
	    }
	    // filter out 0-width segments
	    mm3_per_mm.erase(std::remove_if(mm3_per_mm.begin(), mm3_per_mm.end(), [](double v) { return v < 0.000001; }), mm3_per_mm.end());
	    double volumetric_speed = 0.;
	    if (! mm3_per_mm.empty()) {
	        // In order to honor max_print_speed we need to find a target volumetric
	        // speed that we can use throughout the print. So we define this target
	        // volumetric speed as the volumetric speed produced by printing the
	        // smallest cross-section at the maximum speed: any larger cross-section
	        // will need slower feedrates.
	        volumetric_speed = *std::min_element(mm3_per_mm.begin(), mm3_per_mm.end()) * print.config().max_print_speed.value;
	        // limit such volumetric speed with max_volumetric_speed if set
            //BBS
	        //if (print.config().max_volumetric_speed.value > 0)
	        //    volumetric_speed = std::min(volumetric_speed, print.config().max_volumetric_speed.value);
	    }
	    return volumetric_speed;
	}
#endif

    static void init_ooze_prevention(const Print &print, OozePrevention &ooze_prevention)
	{
	    ooze_prevention.enable = print.config().ooze_prevention.value && ! print.config().single_extruder_multi_material;
	}

	// Fill in print_statistics and return formatted string containing filament statistics to be inserted into G-code comment section.
    static std::string update_print_stats_and_format_filament_stats(
        const bool                   has_wipe_tower,
	    const WipeTowerData         &wipe_tower_data,
	    const std::vector<Extruder> &extruders,
		PrintStatistics 		    &print_statistics)
    {
		std::string filament_stats_string_out;

	    print_statistics.clear();
        print_statistics.total_toolchanges = std::max(0, wipe_tower_data.number_of_toolchanges);
	    if (! extruders.empty()) {
	        std::pair<std::string, unsigned int> out_filament_used_mm ("; filament used [mm] = ", 0);
	        std::pair<std::string, unsigned int> out_filament_used_cm3("; filament used [cm3] = ", 0);
	        std::pair<std::string, unsigned int> out_filament_used_g  ("; filament used [g] = ", 0);
	        std::pair<std::string, unsigned int> out_filament_cost    ("; filament cost = ", 0);
	        for (const Extruder &extruder : extruders) {
	            double used_filament   = extruder.used_filament() + (has_wipe_tower ? wipe_tower_data.used_filament[extruder.id()] : 0.f);
	            double extruded_volume = extruder.extruded_volume() + (has_wipe_tower ? wipe_tower_data.used_filament[extruder.id()] * 2.4052f : 0.f); // assumes 1.75mm filament diameter
	            double filament_weight = extruded_volume * extruder.filament_density() * 0.001;
	            double filament_cost   = filament_weight * extruder.filament_cost()    * 0.001;
                auto append = [&extruder](std::pair<std::string, unsigned int> &dst, const char *tmpl, double value) {
                    assert(is_decimal_separator_point());
	                while (dst.second < extruder.id()) {
	                    // Fill in the non-printing extruders with zeros.
	                    dst.first += (dst.second > 0) ? ", 0" : "0";
	                    ++ dst.second;
	                }
	                if (dst.second > 0)
	                    dst.first += ", ";
	                char buf[64];
					sprintf(buf, tmpl, value);
	                dst.first += buf;
	                ++ dst.second;
	            };
	            append(out_filament_used_mm,  "%.2lf", used_filament);
	            append(out_filament_used_cm3, "%.2lf", extruded_volume * 0.001);
	            if (filament_weight > 0.) {
	                print_statistics.total_weight = print_statistics.total_weight + filament_weight;
	                append(out_filament_used_g, "%.2lf", filament_weight);
	                if (filament_cost > 0.) {
	                    print_statistics.total_cost = print_statistics.total_cost + filament_cost;
	                    append(out_filament_cost, "%.2lf", filament_cost);
	                }
	            }
	            print_statistics.total_used_filament += used_filament;
	            print_statistics.total_extruded_volume += extruded_volume;
	            print_statistics.total_wipe_tower_filament += has_wipe_tower ? used_filament - extruder.used_filament() : 0.;
	            print_statistics.total_wipe_tower_cost += has_wipe_tower ? (extruded_volume - extruder.extruded_volume())* extruder.filament_density() * 0.001 * extruder.filament_cost() * 0.001 : 0.;
	        }
	        filament_stats_string_out += out_filament_used_mm.first;
            filament_stats_string_out += "\n" + out_filament_used_cm3.first;
            if (out_filament_used_g.second)
                filament_stats_string_out += "\n" + out_filament_used_g.first;
            if (out_filament_cost.second)
               filament_stats_string_out += "\n" + out_filament_cost.first;
            filament_stats_string_out += "\n";
        }
        return filament_stats_string_out;
    }
}

#if 0
// Sort the PrintObjects by their increasing Z, likely useful for avoiding colisions on Deltas during sequential prints.
static inline std::vector<const PrintInstance*> sort_object_instances_by_max_z(const Print &print)
{
    std::vector<const PrintObject*> objects(print.objects().begin(), print.objects().end());
    std::sort(objects.begin(), objects.end(), [](const PrintObject *po1, const PrintObject *po2) { return po1->height() < po2->height(); });
    std::vector<const PrintInstance*> instances;
    instances.reserve(objects.size());
    for (const PrintObject *object : objects)
        for (size_t i = 0; i < object->instances().size(); ++ i)
            instances.emplace_back(&object->instances()[i]);
    return instances;
}
#endif

// Produce a vector of PrintObjects in the order of their respective ModelObjects in print.model().
//BBS: add sort logic for seq-print
std::vector<const PrintInstance*> sort_object_instances_by_model_order(const Print& print, bool init_order)
{
    auto find_object_index = [](const Model& model, const ModelObject* obj) {
        for (int index = 0; index < model.objects.size(); index++)
        {
            if (model.objects[index] == obj)
                return index;
        }
        return -1;
    };

    // Build up map from ModelInstance* to PrintInstance*
    std::vector<std::pair<const ModelInstance*, const PrintInstance*>> model_instance_to_print_instance;
    model_instance_to_print_instance.reserve(print.num_object_instances());
    for (const PrintObject *print_object : print.objects())
        for (const PrintInstance &print_instance : print_object->instances())
        {
            if (init_order)
                const_cast<ModelInstance*>(print_instance.model_instance)->arrange_order = find_object_index(print.model(), print_object->model_object());
            model_instance_to_print_instance.emplace_back(print_instance.model_instance, &print_instance);
        }
    std::sort(model_instance_to_print_instance.begin(), model_instance_to_print_instance.end(), [](auto &l, auto &r) { return l.first->arrange_order < r.first->arrange_order; });
    if (init_order) {
        // Re-assign the arrange_order so each instance has a unique order number
        for (int k = 0; k < model_instance_to_print_instance.size(); k++) {
            const_cast<ModelInstance*>(model_instance_to_print_instance[k].first)->arrange_order = k + 1;
        }
    }

    std::vector<const PrintInstance*> instances;
    instances.reserve(model_instance_to_print_instance.size());
    for (const ModelObject *model_object : print.model().objects)
        for (const ModelInstance *model_instance : model_object->instances) {
            auto it = std::lower_bound(model_instance_to_print_instance.begin(), model_instance_to_print_instance.end(), std::make_pair(model_instance, nullptr), [](auto &l, auto &r) { return l.first->arrange_order < r.first->arrange_order; });
            if (it != model_instance_to_print_instance.end() && it->first == model_instance)
                instances.emplace_back(it->second);
        }
    std::sort(instances.begin(), instances.end(), [](auto& l, auto& r) { return l->model_instance->arrange_order < r->model_instance->arrange_order; });
    return instances;
}

enum BambuBedType {
    bbtUnknown = 0,
    bbtCoolPlate = 1,
    bbtEngineeringPlate = 2,
    bbtHighTemperaturePlate = 3,
    bbtTexturedPEIPlate         = 4,
    bbtSuperTackPlate = 5,
};

static BambuBedType to_bambu_bed_type(BedType type)
{
    BambuBedType bambu_bed_type = bbtUnknown;
    if (type == btPC)
        bambu_bed_type = bbtCoolPlate;
    else if (type == btEP)
        bambu_bed_type = bbtEngineeringPlate;
    else if (type == btPEI)
        bambu_bed_type = bbtHighTemperaturePlate;
    else if (type == btPTE)
        bambu_bed_type = bbtTexturedPEIPlate;
    else if (type == btPCT)
        bambu_bed_type = bbtCoolPlate;
    else if (type == btSuperTack)
        bambu_bed_type = bbtSuperTackPlate;

    return bambu_bed_type;
}

void GCode::_do_export(Print& print, GCodeOutputStream &file, ThumbnailsGeneratorCallback thumbnail_cb)
{
    PROFILE_FUNC();
    GCodeSPProfile::Scope sp_prof_scope(GCodeSPProfile::phExport);

    // modifies m_silent_time_estimator_enabled
    DoExport::init_gcode_processor(print.config(), m_processor, m_silent_time_estimator_enabled);
    // resets analyzer's tracking data
    m_last_height  = 0.f;
    m_last_layer_z = 0.f;
    m_max_layer_z  = 0.f;
    m_last_width = 0.f;
    m_is_role_based_fan_on.fill(false);
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
    m_last_mm3_per_mm = 0.;
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING

    m_fan_mover.release();

    // How many times will be change_layer() called?
    // change_layer() in turn increments the progress bar status.
    m_layer_count = 0;
    if (print.config().print_sequence == PrintSequence::ByObject) {
        // Add each of the object's layers separately.
        for (auto object : print.objects()) {
            std::vector<coordf_t> zs;
            zs.reserve(object->layers().size() + object->support_layers().size());
            for (auto layer : object->layers())
                zs.push_back(layer->print_z);
            for (auto layer : object->support_layers())
                zs.push_back(layer->print_z);
            std::sort(zs.begin(), zs.end());
            //BBS: merge numerically very close Z values.
            auto end_it = std::unique(zs.begin(), zs.end());
            unsigned int temp_layer_count = (unsigned int)(end_it - zs.begin());
            for (auto it = zs.begin(); it != end_it - 1; it++) {
                if (abs(*it - *(it + 1)) < EPSILON)
                    temp_layer_count--;
            }
            m_layer_count += (unsigned int)(object->instances().size() * temp_layer_count);
        }
    } else {
        // Print all objects with the same print_z together.
        std::vector<coordf_t> zs;
        for (auto object : print.objects()) {
            zs.reserve(zs.size() + object->layers().size() + object->support_layers().size());
            for (auto layer : object->layers())
                zs.push_back(layer->print_z);
            for (auto layer : object->support_layers())
                zs.push_back(layer->print_z);
        }
        if (!zs.empty())
        {
            std::sort(zs.begin(), zs.end());
            //BBS: merge numerically very close Z values.
            auto end_it = std::unique(zs.begin(), zs.end());
            m_layer_count = (unsigned int)(end_it - zs.begin());
            for (auto it = zs.begin(); it != end_it - 1; it++) {
                if (abs(*it - *(it + 1)) < EPSILON)
                    m_layer_count--;
            }
        }
    }
    print.throw_if_canceled();

    m_enable_cooling_markers = true;
    this->apply_print_config(print.config());

    //m_volumetric_speed = DoExport::autospeed_volumetric_limit(print);
    print.throw_if_canceled();

    if (print.config().spiral_mode.value)
        m_spiral_vase = make_unique<SpiralVase>(print.config());

    // Pellet screw law (Ginger): with the law on, the PressureEqualizer runs only with the law's Flow change slope, inside
    // its runs (the stops are set where the law is created).
    const bool screw_law_on = PelletScrewLaw::enabled(print.config());
    const double screw_law_slope = print.config().screw_law_flow_slope.values.empty() ? 0. : print.config().screw_law_flow_slope.get_at(0);
    if (print.config().max_volumetric_extrusion_rate_slope.value > 0 && !screw_law_on) {
        m_pressure_equalizer = make_unique<PressureEqualizer>(print.config());
        m_enable_extrusion_role_markers = (bool)m_pressure_equalizer;
    } else if (screw_law_on && screw_law_slope > 0) {
        m_pressure_equalizer = make_unique<PressureEqualizer>(print.config());
        m_pressure_equalizer->set_screw_law(float(screw_law_slope),
                                            float(print.config().max_volumetric_extrusion_rate_slope_segment_length.value),
                                            print.config().extrusion_rate_smoothing_external_perimeter_only.value);
        m_enable_extrusion_role_markers = true;
    } else
        m_enable_extrusion_role_markers = false;

    if (!print.config().small_area_infill_flow_compensation_model.empty())
        m_small_area_infill_flow_compensator = make_unique<SmallAreaInfillFlowCompensator>(print.config());
    
    // Orca: Don't output Header block if BTT thumbnail is identified in the list
    // Get the thumbnails value as a string
    std::string thumbnails_value = print.config().option<ConfigOptionString>("thumbnails")->value;
    // search string for the BTT_TFT label
    bool has_BTT_thumbnail = (thumbnails_value.find("BTT_TFT") != std::string::npos);
    
    if(!has_BTT_thumbnail){   
        file.write_format("; HEADER_BLOCK_START\n");
        // Write information on the generator.
        file.write_format("; generated by %s on %s\n", Slic3r::header_slic3r_generated().c_str(), Slic3r::Utils::local_timestamp().c_str());
        //BBS: total layer number
        file.write_format(";%s\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Total_Layer_Number_Placeholder).c_str());

    {
        std::string filament_density_list = "; filament_density: ";
        (filament_density_list+=m_config.filament_density.serialize()) +='\n';
        file.writeln(filament_density_list);

        std::string filament_diameter_list = "; filament_diameter: ";
        (filament_diameter_list += m_config.filament_diameter.serialize()) += '\n';
        file.writeln(filament_diameter_list);

        coordf_t max_height_z = -1;
        for (const auto& object : print.objects())
            max_height_z = std::max(object->layers().back()->print_z, max_height_z);

        std::ostringstream max_height_z_tip;
        max_height_z_tip<<"; max_z_height: " << std::fixed << std::setprecision(2) << max_height_z << '\n';
        file.writeln(max_height_z_tip.str());

        // Ginger: settings forced by the pellet screw law (PelletScrewLaw::takeover in Print::apply)
        for (const std::string &t : print.screw_law_takeover())
            file.write_format("; screw_law_takeover: %s\n", t.c_str());
    }

    file.write_format("; HEADER_BLOCK_END\n\n");
    }
    
      // BBS: write global config at the beginning of gcode file because printer
      // need these config information
      // Append full config, delimited by two 'phony' configuration keys
      // CONFIG_BLOCK_START and CONFIG_BLOCK_END. The delimiters are structured
      // as configuration key / value pairs to be parsable by older versions of
      // PrusaSlicer G-code viewer.
    {
        if (false) {
            file.write("; CONFIG_BLOCK_START\n");
            std::string full_config;
            append_full_config(print, full_config);
            if (!full_config.empty())
                file.write(full_config);

            // SoftFever: write compatiple image
            int first_layer_bed_temperature = get_bed_temperature(0, true, print.config().curr_bed_type);
            file.write_format("; first_layer_bed_temperature = %d\n",
                                first_layer_bed_temperature);
            file.write_format(
                "; first_layer_temperature = %d\n",
                print.config().nozzle_temperature_initial_layer.get_at(0));
            file.write("; CONFIG_BLOCK_END\n\n");
        } else if (thumbnail_cb != nullptr) {
            // generate the thumbnails
            auto [thumbnails, errors] = GCodeThumbnails::make_and_check_thumbnail_list(print.full_print_config());

            if (errors != enum_bitmask<ThumbnailError>()) {
                std::string error_str = format("Invalid thumbnails value:");
                error_str += GCodeThumbnails::get_error_string(errors);
                throw Slic3r::ExportError(error_str);
            }

            if (!thumbnails.empty())
                GCodeThumbnails::export_thumbnails_to_file(
                    thumbnail_cb, print.get_plate_index(), thumbnails, [&file](const char* sz) { file.write(sz); }, [&print]() { print.throw_if_canceled(); });
        }
    }


    // Write some terse information on the slicing parameters.
    const PrintObject *first_object         = print.objects().front();
    const double       layer_height         = first_object->config().layer_height.value;
    const double       initial_layer_print_height   = print.config().initial_layer_print_height.value;
    for (size_t region_id = 0; region_id < print.num_print_regions(); ++ region_id) {
        const PrintRegion &region = print.get_print_region(region_id);
        file.write_format("; external perimeters extrusion width = %.2fmm\n", region.flow(*first_object, frExternalPerimeter, layer_height).width());
        file.write_format("; perimeters extrusion width = %.2fmm\n",          region.flow(*first_object, frPerimeter,         layer_height).width());
        file.write_format("; infill extrusion width = %.2fmm\n",              region.flow(*first_object, frInfill,            layer_height).width());
        file.write_format("; solid infill extrusion width = %.2fmm\n",        region.flow(*first_object, frSolidInfill,       layer_height).width());
        file.write_format("; top infill extrusion width = %.2fmm\n",          region.flow(*first_object, frTopSolidInfill,    layer_height).width());
        if (print.has_support_material())
            file.write_format("; support material extrusion width = %.2fmm\n", support_material_flow(first_object).width());
        if (print.config().initial_layer_line_width.value > 0)
            file.write_format("; first layer extrusion width = %.2fmm\n",   region.flow(*first_object, frPerimeter, initial_layer_print_height, true).width());
        file.write_format("\n");
    }

    file.write_format("; EXECUTABLE_BLOCK_START\n");

    // SoftFever
    if( m_enable_exclude_object)
        file.write(set_object_info(&print));

    // adds tags for time estimators
    file.write_format(";%s\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::First_Line_M73_Placeholder).c_str());

    // Prepare the helper object for replacing placeholders in custom G-code and output filename.
    m_placeholder_parser_integration.parser = print.placeholder_parser();
    m_placeholder_parser_integration.parser.update_timestamp();
    m_placeholder_parser_integration.parser.update_user_name();
    m_placeholder_parser_integration.context.rng = std::mt19937(std::chrono::high_resolution_clock::now().time_since_epoch().count());
    // Enable passing global variables between PlaceholderParser invocations.
    m_placeholder_parser_integration.context.global_config = std::make_unique<DynamicConfig>();
    print.update_object_placeholders(m_placeholder_parser_integration.parser.config_writable(), ".gcode");

    // Get optimal tool ordering to minimize tool switches of a multi-exruder print.
    // For a print by objects, find the 1st printing object.
    ToolOrdering tool_ordering;
    unsigned int initial_extruder_id = (unsigned int)-1;
    //BBS: first non-support filament extruder
    unsigned int initial_non_support_extruder_id;
    unsigned int final_extruder_id   = (unsigned int)-1;
    bool         has_wipe_tower      = false;
    std::vector<const PrintInstance*> 					print_object_instances_ordering;
    std::vector<const PrintInstance*>::const_iterator 	print_object_instance_sequential_active;
    if (print.config().print_sequence == PrintSequence::ByObject) {
        // Order object instances for sequential print.
        print_object_instances_ordering = sort_object_instances_by_model_order(print);
//        print_object_instances_ordering = sort_object_instances_by_max_z(print);
        // Find the 1st printing object, find its tool ordering and the initial extruder ID.
        print_object_instance_sequential_active = print_object_instances_ordering.begin();
        for (; print_object_instance_sequential_active != print_object_instances_ordering.end(); ++ print_object_instance_sequential_active) {
            tool_ordering = ToolOrdering(*(*print_object_instance_sequential_active)->print_object, initial_extruder_id);
            if ((initial_extruder_id = tool_ordering.first_extruder()) != static_cast<unsigned int>(-1)) {
                //BBS: try to find the non-support filament extruder if is multi color and initial_extruder is support filament
                initial_non_support_extruder_id = initial_extruder_id;
                if (tool_ordering.all_extruders().size() > 1 && print.config().filament_is_support.get_at(initial_extruder_id)) {
                    bool has_non_support_filament = false;
                    for (unsigned int extruder : tool_ordering.all_extruders()) {
                        if (!print.config().filament_is_support.get_at(extruder)) {
                            has_non_support_filament = true;
                            break;
                        }
                    }
                    //BBS: find the non-support filament extruder of object
                    if (has_non_support_filament)
                        for (LayerTools layer_tools : tool_ordering.layer_tools()) {
                            if (!layer_tools.has_object)
                                continue;
                            for (unsigned int extruder : layer_tools.extruders) {
                                if (print.config().filament_is_support.get_at(extruder))
                                    continue;
                                initial_non_support_extruder_id = extruder;
                                break;
                            }
                        }
                }

                break;
            }
        }
        if (initial_extruder_id == static_cast<unsigned int>(-1))
            // No object to print was found, cancel the G-code export.
            throw Slic3r::SlicingError(_(L("No object can be printed. Maybe too small")));
        // We don't allow switching of extruders per layer by Model::custom_gcode_per_print_z in sequential mode.
        // Use the extruder IDs collected from Regions.
        this->set_extruders(print.extruders());

        has_wipe_tower = print.has_wipe_tower() && tool_ordering.has_wipe_tower();
    } else {
        // Find tool ordering for all the objects at once, and the initial extruder ID.
        // If the tool ordering has been pre-calculated by Print class for wipe tower already, reuse it.
        tool_ordering = print.tool_ordering();
        tool_ordering.assign_custom_gcodes(print);
        if (tool_ordering.all_extruders().empty())
            // No object to print was found, cancel the G-code export.
            throw Slic3r::SlicingError(_(L("No object can be printed. Maybe too small")));
        has_wipe_tower = print.has_wipe_tower() && tool_ordering.has_wipe_tower();
        // Orca: support all extruder priming
        initial_extruder_id = (has_wipe_tower && !print.config().single_extruder_multi_material_priming) ?
            // The priming towers will be skipped.
            tool_ordering.all_extruders().back() :
            // Don't skip the priming towers.
            tool_ordering.first_extruder();

        //BBS: try to find the non-support filament extruder if is multi color and initial_extruder is support filament
        if (initial_extruder_id != static_cast<unsigned int>(-1)) {
            initial_non_support_extruder_id = initial_extruder_id;
            if (tool_ordering.all_extruders().size() > 1 && print.config().filament_is_support.get_at(initial_extruder_id)) {
                bool has_non_support_filament = false;
                for (unsigned int extruder : tool_ordering.all_extruders()) {
                    if (!print.config().filament_is_support.get_at(extruder)) {
                        has_non_support_filament = true;
                        break;
                    }
                }
                //BBS: find the non-support filament extruder of object
                if (has_non_support_filament)
                    for (LayerTools layer_tools : tool_ordering.layer_tools()) {
                        if (!layer_tools.has_object)
                            continue;
                        for (unsigned int extruder : layer_tools.extruders) {
                            if (print.config().filament_is_support.get_at(extruder))
                                continue;
                            initial_non_support_extruder_id = extruder;
                            break;
                        }
                    }
            }
        }

        // In non-sequential print, the printing extruders may have been modified by the extruder switches stored in Model::custom_gcode_per_print_z.
        // Therefore initialize the printing extruders from there.
        this->set_extruders(tool_ordering.all_extruders());
        print_object_instances_ordering = 
            // By default, order object instances using a nearest neighbor search.
            print.config().print_order == PrintOrder::Default ? chain_print_object_instances(print)
            // Otherwise same order as the object list
            : sort_object_instances_by_model_order(print);
    }
    if (initial_extruder_id == (unsigned int)-1) {
        // Nothing to print!
        initial_extruder_id = 0;
        initial_non_support_extruder_id = 0;
        final_extruder_id   = 0;
    } else {
        final_extruder_id = tool_ordering.last_extruder();
        assert(final_extruder_id != (unsigned int)-1);
    }
    print.throw_if_canceled();

    m_cooling_buffer = make_unique<CoolingBuffer>(*this);
    m_cooling_buffer->set_current_extruder(initial_extruder_id);
    
    // Orca: Initialise AdaptivePA processor filter
    m_pa_processor = std::make_unique<AdaptivePAProcessor>(*this, tool_ordering.all_extruders());

    // Emit machine envelope limits for the Marlin firmware.
    this->print_machine_envelope(file, print);

    // Disable fan.
    if (m_config.auxiliary_fan.value && print.config().close_fan_the_first_x_layers.get_at(initial_extruder_id)) {
        file.write(m_writer.set_fan(0));
        //BBS: disable additional fan
        file.write(m_writer.set_additional_fan(0));
    }

    // Update output variables after the extruders were initialized.
    m_placeholder_parser_integration.init(m_writer);
    // Let the start-up script prime the 1st printing tool.
    this->placeholder_parser().set("initial_tool", initial_extruder_id);
    this->placeholder_parser().set("initial_extruder", initial_extruder_id);
    //BBS
    this->placeholder_parser().set("initial_no_support_tool", initial_non_support_extruder_id);
    this->placeholder_parser().set("initial_no_support_extruder", initial_non_support_extruder_id);
    this->placeholder_parser().set("current_extruder", initial_extruder_id);
    //Orca: set the key for compatibilty
    this->placeholder_parser().set("retraction_distance_when_cut", m_config.retraction_distances_when_cut.get_at(initial_extruder_id));
    this->placeholder_parser().set("long_retraction_when_cut", m_config.long_retractions_when_cut.get_at(initial_extruder_id));
    this->placeholder_parser().set("temperature", new ConfigOptionInts(print.config().nozzle_temperature));


    this->placeholder_parser().set("retraction_distances_when_cut", new ConfigOptionFloats(m_config.retraction_distances_when_cut));
    this->placeholder_parser().set("long_retractions_when_cut",new ConfigOptionBools(m_config.long_retractions_when_cut));
    //Set variable for total layer count so it can be used in custom gcode.
    this->placeholder_parser().set("total_layer_count", m_layer_count);
    // Useful for sequential prints.
    this->placeholder_parser().set("current_object_idx", 0);
    // For the start / end G-code to do the priming and final filament pull in case there is no wipe tower provided.
    this->placeholder_parser().set("has_wipe_tower", has_wipe_tower);
    this->placeholder_parser().set("has_single_extruder_multi_material_priming", has_wipe_tower && print.config().single_extruder_multi_material_priming);
    this->placeholder_parser().set("total_toolchanges", std::max(0, print.wipe_tower_data().number_of_toolchanges)); // Check for negative toolchanges (single extruder mode) and set to 0 (no tool change).
    this->placeholder_parser().set("num_extruders", int(print.config().nozzle_diameter.values.size()));
    this->placeholder_parser().set("retract_length", new ConfigOptionFloats(print.config().retraction_length));

    //Orca: support max MAXIMUM_EXTRUDER_NUMBER extruders/filaments
    std::vector<unsigned char> is_extruder_used(std::max(size_t(MAXIMUM_EXTRUDER_NUMBER), print.config().filament_diameter.size()), 0);
    for (unsigned int extruder : tool_ordering.all_extruders())
        is_extruder_used[extruder] = true;
    this->placeholder_parser().set("is_extruder_used", new ConfigOptionBools(is_extruder_used));

    {
        BoundingBoxf bbox_bed(print.config().printable_area.values);
        Vec2f plate_offset = m_writer.get_xy_offset();
        this->placeholder_parser().set("print_bed_min", new ConfigOptionFloats({ bbox_bed.min.x(), bbox_bed.min.y()}));
        this->placeholder_parser().set("print_bed_max", new ConfigOptionFloats({ bbox_bed.max.x(), bbox_bed.max.y()}));
        this->placeholder_parser().set("print_bed_size", new ConfigOptionFloats({ bbox_bed.size().x(), bbox_bed.size().y() }));

        BoundingBoxf bbox;
        auto pts = std::make_unique<ConfigOptionPoints>();
        {
            // Convex hull of the 1st layer extrusions, for bed leveling and placing the initial purge line.
            // It encompasses the object extrusions, support extrusions, skirt, brim, wipe tower.
            // It does NOT encompass user extrusions generated by custom G-code,
            // therefore it does NOT encompass the initial purge line.
            // It does NOT encompass MMU/MMU2 starting (wipe) areas.
            pts->values.reserve(print.first_layer_convex_hull().size());
            for (const Point &pt : print.first_layer_convex_hull().points)
                pts->values.emplace_back(print.translate_to_print_space(pt));
            bbox = BoundingBoxf((pts->values));
        }
        this->placeholder_parser().set("first_layer_print_convex_hull", pts.release());
        this->placeholder_parser().set("first_layer_print_min", new ConfigOptionFloats({bbox.min.x(), bbox.min.y()}));
        this->placeholder_parser().set("first_layer_print_max", new ConfigOptionFloats({bbox.max.x(), bbox.max.y()}));
        this->placeholder_parser().set("first_layer_print_size", new ConfigOptionFloats({ bbox.size().x(), bbox.size().y() }));

        {  
            // use first layer convex_hull union with each object's bbox to check whether in head detect zone
            Polygons object_projections;
            for (auto& obj : print.objects()) {
                for (auto& instance : obj->instances()) {
                    const auto& bbox = instance.get_bounding_box();
                    Point min_p{ coord_t(scale_(bbox.min.x())),coord_t(scale_(bbox.min.y())) };
                    Point max_p{ coord_t(scale_(bbox.max.x())),coord_t(scale_(bbox.max.y())) };
                    Polygon instance_projection = {
                        {min_p.x(),min_p.y()},
                        {max_p.x(),min_p.y()},
                        {max_p.x(),max_p.y()},
                        {min_p.x(),max_p.y()}
                    };
                    object_projections.emplace_back(std::move(instance_projection));
                }
            }
            object_projections.emplace_back(print.first_layer_convex_hull());

            Polygons project_polys = union_(object_projections);
            Polygon  head_wrap_detect_zone;
            for (auto& point : print.config().head_wrap_detect_zone.values)
                head_wrap_detect_zone.append(scale_(point).cast<coord_t>() + scale_(plate_offset).cast<coord_t>());

            this->placeholder_parser().set("in_head_wrap_detect_zone", !intersection_pl(project_polys, {head_wrap_detect_zone}).empty());
        }

        BoundingBoxf mesh_bbox(m_config.bed_mesh_min, m_config.bed_mesh_max);
        auto         mesh_margin = m_config.adaptive_bed_mesh_margin.value;
        mesh_bbox.min            = mesh_bbox.min.cwiseMax((bbox.min.array() - mesh_margin).matrix());
        mesh_bbox.max            = mesh_bbox.max.cwiseMin((bbox.max.array() + mesh_margin).matrix());
        this->placeholder_parser().set("adaptive_bed_mesh_min", new ConfigOptionFloats({mesh_bbox.min.x(), mesh_bbox.min.y()}));
        this->placeholder_parser().set("adaptive_bed_mesh_max", new ConfigOptionFloats({mesh_bbox.max.x(), mesh_bbox.max.y()}));

        auto probe_dist_x  = std::max(1., m_config.bed_mesh_probe_distance.value.x());
        auto probe_dist_y  = std::max(1., m_config.bed_mesh_probe_distance.value.y());
        int  probe_count_x = std::max(3, (int) std::ceil(mesh_bbox.size().x() / probe_dist_x));
        int  probe_count_y = std::max(3, (int) std::ceil(mesh_bbox.size().y() / probe_dist_y));
        auto bed_mesh_algo = "bicubic";
        if (probe_count_x * probe_count_y <= 6) { // lagrange needs up to a total of 6 mesh points
            bed_mesh_algo = "lagrange";
        }
        else
            if(print.config().gcode_flavor == gcfKlipper){
              // bicubic needs 4 probe points per axis
              probe_count_x = std::max(probe_count_x,4);
              probe_count_y = std::max(probe_count_y,4);
            }
        this->placeholder_parser().set("bed_mesh_probe_count", new ConfigOptionInts({probe_count_x, probe_count_y}));
        this->placeholder_parser().set("bed_mesh_algo", bed_mesh_algo);
        // get center without wipe tower
        BoundingBoxf bbox_wo_wt; // bounding box without wipe tower
        for (auto &objPtr : print.objects()) {
            BBoxData data;
            bbox_wo_wt.merge(unscaled(objPtr->get_first_layer_bbox(data.area, data.layer_height, data.name)));
        }
        auto center = bbox_wo_wt.center();
        this->placeholder_parser().set("first_layer_center_no_wipe_tower", new ConfigOptionFloats{ {center.x(),center.y()}});
    }
    bool activate_chamber_temp_control = false;
    auto max_chamber_temp              = 0;
    for (const auto &extruder : m_writer.extruders()) {
        activate_chamber_temp_control |= m_config.activate_chamber_temp_control.get_at(extruder.id());
        max_chamber_temp = std::max(max_chamber_temp, m_config.chamber_temperature.get_at(extruder.id()));
    }
    float outer_wall_volumetric_speed = 0.0f;
    {
        int curr_bed_type = m_config.curr_bed_type.getInt();

        std::string first_layer_bed_temp_str;
        const ConfigOptionInts* first_bed_temp_opt = m_config.option<ConfigOptionInts>(get_bed_temp_1st_layer_key((BedType)curr_bed_type));
        const ConfigOptionInts* bed_temp_opt = m_config.option<ConfigOptionInts>(get_bed_temp_key((BedType)curr_bed_type));
        this->placeholder_parser().set("bed_temperature_initial_layer", new ConfigOptionInts(*first_bed_temp_opt));
        this->placeholder_parser().set("bed_temperature", new ConfigOptionInts(*bed_temp_opt));
        this->placeholder_parser().set("bed_temperature_initial_layer_single", new ConfigOptionInt(first_bed_temp_opt->get_at(initial_extruder_id)));
        this->placeholder_parser().set("bed_temperature_initial_layer_vector", new ConfigOptionString());
        this->placeholder_parser().set("chamber_temperature",new ConfigOptionInts(m_config.chamber_temperature));
        this->placeholder_parser().set("overall_chamber_temperature", new ConfigOptionInt(max_chamber_temp));

        // SoftFever: support variables `first_layer_temperature` and `first_layer_bed_temperature`
        this->placeholder_parser().set("first_layer_bed_temperature", new ConfigOptionInts(*first_bed_temp_opt));
        this->placeholder_parser().set("first_layer_temperature", new ConfigOptionInts(m_config.nozzle_temperature_initial_layer));
        this->placeholder_parser().set("max_print_height",new ConfigOptionInt(m_config.printable_height));
        this->placeholder_parser().set("z_offset", new ConfigOptionFloat(m_config.z_offset));
        this->placeholder_parser().set("model_name", new ConfigOptionString(print.get_model_name()));
        this->placeholder_parser().set("plate_number", new ConfigOptionString(print.get_plate_number_formatted()));
        this->placeholder_parser().set("plate_name", new ConfigOptionString(print.get_plate_name()));
        this->placeholder_parser().set("first_layer_height", new ConfigOptionFloat(m_config.initial_layer_print_height.value));

        //add during_print_exhaust_fan_speed
        std::vector<int> during_print_exhaust_fan_speed_num;
        during_print_exhaust_fan_speed_num.reserve(m_config.during_print_exhaust_fan_speed.size());
        for (const auto& item : m_config.during_print_exhaust_fan_speed.values)
            during_print_exhaust_fan_speed_num.emplace_back((int)(item / 100.0 * 255));
        this->placeholder_parser().set("during_print_exhaust_fan_speed_num",new ConfigOptionInts(during_print_exhaust_fan_speed_num));

        // calculate the volumetric speed of outer wall. Ignore per-object setting and multi-filament, and just use the default setting
        {

            float filament_max_volumetric_speed = m_config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->get_at(initial_non_support_extruder_id);
            const double nozzle_diameter = m_config.nozzle_diameter.get_at(initial_non_support_extruder_id);
            float outer_wall_line_width = print.default_region_config().get_abs_value("outer_wall_line_width", nozzle_diameter);
            if (outer_wall_line_width == 0.0) {
                float default_line_width =  print.default_object_config().get_abs_value("line_width", nozzle_diameter);
                outer_wall_line_width = default_line_width == 0.0 ? nozzle_diameter : default_line_width;
            }
            Flow outer_wall_flow = Flow(outer_wall_line_width, m_config.layer_height, m_config.nozzle_diameter.get_at(initial_non_support_extruder_id));
            float outer_wall_speed = print.default_region_config().outer_wall_speed.value;
            outer_wall_volumetric_speed = outer_wall_speed * outer_wall_flow.mm3_per_mm();
            if (outer_wall_volumetric_speed > filament_max_volumetric_speed)
                outer_wall_volumetric_speed = filament_max_volumetric_speed;
            this->placeholder_parser().set("outer_wall_volumetric_speed", new ConfigOptionFloat(outer_wall_volumetric_speed));
        }

    }
    std::string machine_start_gcode = this->placeholder_parser_process("machine_start_gcode", print.config().machine_start_gcode.value, initial_extruder_id);
    if (print.config().gcode_flavor != gcfKlipper) {
        // Set bed temperature if the start G-code does not contain any bed temp control G-codes.
        this->_print_first_layer_bed_temperature(file, print, machine_start_gcode, initial_extruder_id, true);
        // Set extruder(s) temperature before and after start G-code.
        this->_print_first_layer_extruder_temperatures(file, print, machine_start_gcode, initial_extruder_id, false);
    }

    // adds tag for processor
    file.write_format(";%s%s\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role).c_str(), ExtrusionEntity::role_to_string(erCustom).c_str());

    // Orca: set chamber temperature at the beginning of gcode file
    if (activate_chamber_temp_control && max_chamber_temp > 0)
        file.write(m_writer.set_chamber_temperature(max_chamber_temp, true)); // set chamber_temperature

    // Write the custom start G-code
    file.writeln(machine_start_gcode);

    //BBS: gcode writer doesn't know where the real position of extruder is after inserting custom gcode
    m_writer.set_current_position_clear(false);
    m_start_gcode_filament = GCodeProcessor::get_gcode_last_filament(machine_start_gcode);

    //flush FanMover buffer to avoid modifying the start gcode if it's manual.
    if (!machine_start_gcode.empty() && this->m_fan_mover.get() != nullptr)
        file.write(this->m_fan_mover.get()->process_gcode("", true));

    // Process filament-specific gcode.
   /* if (has_wipe_tower) {
        // Wipe tower will control the extruder switching, it will call the filament_start_gcode.
    } else {
            DynamicConfig config;
            config.set_key_value("filament_extruder_id", new ConfigOptionInt(int(initial_extruder_id)));
            file.writeln(this->placeholder_parser_process("filament_start_gcode", print.config().filament_start_gcode.values[initial_extruder_id], initial_extruder_id, &config));
    }
*/
    // Orca: when activate_air_filtration is set on any extruder, find and set the highest during_print_exhaust_fan_speed
    bool activate_air_filtration        = false;
    int  during_print_exhaust_fan_speed = 0;
    for (const auto &extruder : m_writer.extruders()) {
        activate_air_filtration |= m_config.activate_air_filtration.get_at(extruder.id());
        if (m_config.activate_air_filtration.get_at(extruder.id()))
            during_print_exhaust_fan_speed = std::max(during_print_exhaust_fan_speed,
                                                      m_config.during_print_exhaust_fan_speed.get_at(extruder.id()));
    }
    if (activate_air_filtration)
        file.write(m_writer.set_exhaust_fan(during_print_exhaust_fan_speed, true));

    print.throw_if_canceled();

    // Set other general things.
    file.write(this->preamble());

    // Calculate wiping points if needed
    DoExport::init_ooze_prevention(print, m_ooze_prevention);
    print.throw_if_canceled();

    // Collect custom seam data from all objects.
    std::function<void(void)> throw_if_canceled_func = [&print]() { print.throw_if_canceled(); };
    { GCodeSPProfile::Scope sp_prof_seam(GCodeSPProfile::phSeamPlacer);
    m_seam_placer.init(print, throw_if_canceled_func); }

    // BBS: get path for change filament
    if (m_writer.multiple_extruders) {
        std::vector<Vec2d> points = get_path_of_change_filament(print);
        if (points.size() == 3) {
            travel_point_1 = points[0];
            travel_point_2 = points[1];
            travel_point_3 = points[2];
        }
    }

    // Orca: support extruder priming
    if (! (has_wipe_tower && print.config().single_extruder_multi_material_priming))
    {
        // Set initial extruder only after custom start G-code.
        // Ugly hack: Do not set the initial extruder if the extruder is primed using the MMU priming towers at the edge of the print bed.
        file.write(this->set_extruder(initial_extruder_id, 0.));
    }
    // BBS: set that indicates objs with brim
    for (auto iter = print.m_brimMap.begin(); iter != print.m_brimMap.end(); ++iter) {
        if (!iter->second.empty())
            this->m_objsWithBrim.insert(iter->first);
    }
    for (auto iter = print.m_supportBrimMap.begin(); iter != print.m_supportBrimMap.end(); ++iter) {
        if (!iter->second.empty())
            this->m_objSupportsWithBrim.insert(iter->first);
    }
    if (this->m_objsWithBrim.empty() && this->m_objSupportsWithBrim.empty()) m_brim_done = true;

    // Do all objects for each layer.
        if (print.config().print_sequence == PrintSequence::ByObject && !has_wipe_tower) {
            size_t finished_objects = 0;
            const PrintObject *prev_object = (*print_object_instance_sequential_active)->print_object;
            // Pellet screw law (Ginger): one law for all the objects, the screw state carries over from one to the next
            std::unique_ptr<PelletScrewLaw> screw_law_seq = PelletScrewLaw::create(print.config());
            m_screw_law_seq = screw_law_seq.get();
            if (screw_law_seq && m_pressure_equalizer)
                m_pressure_equalizer->set_screw_law_stops(screw_law_seq->params().mach.stop_travel_mm,
                                                          screw_law_seq->params().mach.stop_travel_counts_z);
            for (; print_object_instance_sequential_active != print_object_instances_ordering.end(); ++ print_object_instance_sequential_active) {
                const PrintObject &object = *(*print_object_instance_sequential_active)->print_object;
                if (&object != prev_object || tool_ordering.first_extruder() != final_extruder_id) {
                    tool_ordering = ToolOrdering(object, final_extruder_id);
                    unsigned int new_extruder_id = tool_ordering.first_extruder();
                    if (new_extruder_id == (unsigned int)-1)
                        // Skip this object.
                        continue;
                    initial_extruder_id = new_extruder_id;
                    final_extruder_id   = tool_ordering.last_extruder();
                    assert(final_extruder_id != (unsigned int)-1);
                }
                print.throw_if_canceled();
                this->set_origin(unscale((*print_object_instance_sequential_active)->shift));

                // BBS: prime extruder if extruder change happens before this object instance
                bool prime_extruder = false;
                if (finished_objects > 0) {
                    // Move to the origin position for the copy we're going to print.
                    // This happens before Z goes down to layer 0 again, so that no collision happens hopefully.
                    m_enable_cooling_markers = false; // we're not filtering these moves through CoolingBuffer
                    m_avoid_crossing_perimeters.use_external_mp_once();
                    // BBS. change tool before moving to origin point.
                    // Ginger: with the screw law these moves go through it too (the stop between the objects, its position)
                    std::string to_next;
                    if (m_writer.need_toolchange(initial_extruder_id)) {
                        const PrintObjectConfig& object_config = object.config();
                        coordf_t initial_layer_print_height = print.config().initial_layer_print_height.value;
                        to_next += this->set_extruder(initial_extruder_id, initial_layer_print_height, true);
                        prime_extruder = true;
                    }
                    else {
                        to_next += this->retract();
                    }
                    to_next += m_writer.travel_to_z(m_max_layer_z);
                    to_next += this->travel_to(Point(0, 0), erNone, "move to origin position for next object");
                    file.write(m_screw_law_seq != nullptr ? m_screw_law_seq->process_layer(std::move(to_next)) : to_next);
                    m_enable_cooling_markers = true;
                    // Disable motion planner when traveling to first object point.
                    m_avoid_crossing_perimeters.disable_once();
                    // Ff we are printing the bottom layer of an object, and we have already finished
                    // another one, set first layer temperatures. This happens before the Z move
                    // is triggered, so machine has more time to reach such temperatures.
                    this->placeholder_parser().set("current_object_idx", int(finished_objects));
                    std::string printing_by_object_gcode = this->placeholder_parser_process("printing_by_object_gcode", print.config().printing_by_object_gcode.value, initial_extruder_id);
                    // Set first layer bed and extruder temperatures, don't wait for it to reach the temperature.
                    this->_print_first_layer_bed_temperature(file, print, printing_by_object_gcode, initial_extruder_id, false);
                    this->_print_first_layer_extruder_temperatures(file, print, printing_by_object_gcode, initial_extruder_id, false);
                    if (m_screw_law_seq != nullptr)
                        file.write(m_screw_law_seq->process_layer(printing_by_object_gcode + "\n"));
                    else
                        file.writeln(printing_by_object_gcode);
                }
                // Reset the cooling buffer internal state (the current position, feed rate, accelerations).
                m_cooling_buffer->reset(this->writer().get_position());
                m_cooling_buffer->set_current_extruder(initial_extruder_id);
                // Process all layers of a single object instance (sequential mode) with a parallel pipeline:
                // Generate G-code, run the filters (vase mode, cooling buffer), run the G-code analyser
                // and export G-code into file.
                if (m_screw_law_seq != nullptr)
                    m_screw_law_seq->begin_object();
                this->process_layers(print, tool_ordering, collect_layers_to_print(object), *print_object_instance_sequential_active - object.instances().data(), file, prime_extruder);
                ++ finished_objects;
                // Flag indicating whether the nozzle temperature changes from 1st to 2nd layer were performed.
                // Reset it when starting another object from 1st layer.
                m_second_layer_things_done = false;
                prev_object = &object;
            }
            if (screw_law_seq != nullptr)
                screw_law_seq->log_stats();
            m_screw_law_seq = nullptr;
        } else {
            // Sort layers by Z.
            // All extrusion moves with the same top layer height are extruded uninterrupted.
            std::vector<std::pair<coordf_t, std::vector<LayerToPrint>>> layers_to_print = collect_layers_to_print(print);
            // Prusa Multi-Material wipe tower.
            if (has_wipe_tower && ! layers_to_print.empty()) {
                m_wipe_tower.reset(new WipeTowerIntegration(print.config(), print.get_plate_index(), print.get_plate_origin(), * print.wipe_tower_data().priming.get(), print.wipe_tower_data().tool_changes, *print.wipe_tower_data().final_purge.get()));
                //BBS
                file.write(m_writer.travel_to_z(initial_layer_print_height + m_config.z_offset.value, "Move to the first layer height"));

                if (print.config().single_extruder_multi_material_priming) {
                    file.write(m_wipe_tower->prime(*this));
                    // Verify, whether the print overaps the priming extrusions.
                    BoundingBoxf bbox_print(get_print_extrusions_extents(print));
                    coordf_t twolayers_printz = ((layers_to_print.size() == 1) ? layers_to_print.front() : layers_to_print[1]).first + EPSILON;
                    for (const PrintObject *print_object : print.objects())
                        bbox_print.merge(get_print_object_extrusions_extents(*print_object, twolayers_printz));
                    bbox_print.merge(get_wipe_tower_extrusions_extents(print, twolayers_printz));
                    BoundingBoxf bbox_prime(get_wipe_tower_priming_extrusions_extents(print));
                    bbox_prime.offset(0.5f);
                    bool overlap = bbox_prime.overlap(bbox_print);

                    if (print.config().gcode_flavor == gcfMarlinLegacy || print.config().gcode_flavor == gcfMarlinFirmware) {
                        file.write(this->retract());
                        file.write("M300 S800 P500\n"); // Beep for 500ms, tone 800Hz.
                        if (overlap) {
                            // Wait for the user to remove the priming extrusions.
                            file.write("M1 Remove priming towers and click button.\n");
                        } else {
                            // Just wait for a bit to let the user check, that the priming succeeded.
                            //TODO Add a message explaining what the printer is waiting for. This needs a firmware fix.
                            file.write("M1 S10\n");
                        }
                    }
                    else {
                        // This is not Marlin, M1 command is probably not supported.
                        if (overlap) {
                           print.active_step_add_warning(PrintStateBase::WarningLevel::CRITICAL,
                               _(L("Your print is very close to the priming regions. "
                                 "Make sure there is no collision.")));
                        } else {
                           // Just continue printing, no action necessary.
                        }
                    }
                }
                print.throw_if_canceled();
            }
            // Process all layers of all objects (non-sequential mode) with a parallel pipeline:
            // Generate G-code, run the filters (vase mode, cooling buffer), run the G-code analyser
            // and export G-code into file.
            this->process_layers(print, tool_ordering, print_object_instances_ordering, layers_to_print, file);
            if (m_wipe_tower)
                // Purge the extruder, pull out the active filament.
                file.write(m_wipe_tower->finalize(*this));
        }
    //BBS: the last retraction
    // Write end commands to file.
    file.write(this->retract(false, true));

    // if needed, write the gcode_label_objects_end
    {
        std::string gcode;
        m_writer.add_object_change_labels(gcode);
        file.write(gcode);
    }

    file.write(m_writer.set_fan(0));
    //BBS: make sure the additional fan is closed when end
    if(m_config.auxiliary_fan.value)
        file.write(m_writer.set_additional_fan(0));

    // adds tag for processor
    file.write_format(";%s%s\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role).c_str(), ExtrusionEntity::role_to_string(erCustom).c_str());

    // Process filament-specific gcode in extruder order.
    {
        DynamicConfig config;
        config.set_key_value("layer_num", new ConfigOptionInt(m_layer_index));
        //BBS
        config.set_key_value("layer_z",   new ConfigOptionFloat(m_writer.get_position()(2) - m_config.z_offset.value));
        config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
        if (print.config().single_extruder_multi_material) {
            // Process the filament_end_gcode for the active filament only.
            int extruder_id = m_writer.extruder()->id();
            config.set_key_value("filament_extruder_id", new ConfigOptionInt(extruder_id));
            file.writeln(this->placeholder_parser_process("filament_end_gcode", print.config().filament_end_gcode.get_at(extruder_id), extruder_id, &config));
        } else {
            for (const std::string &end_gcode : print.config().filament_end_gcode.values) {
                int extruder_id = (unsigned int)(&end_gcode - &print.config().filament_end_gcode.values.front());
                config.set_key_value("filament_extruder_id", new ConfigOptionInt(extruder_id));
                file.writeln(this->placeholder_parser_process("filament_end_gcode", end_gcode, extruder_id, &config));
            }
        }
        file.writeln(this->placeholder_parser_process("machine_end_gcode", print.config().machine_end_gcode, m_writer.extruder()->id(), &config));
    }
    file.write(m_writer.update_progress(m_layer_count, m_layer_count, true)); // 100%
    file.write(m_writer.postamble());

    if (activate_chamber_temp_control && max_chamber_temp > 0)
        file.write(m_writer.set_chamber_temperature(0, false));  //close chamber_temperature

    if (activate_air_filtration) {
        int complete_print_exhaust_fan_speed = 0;
        for (const auto& extruder : m_writer.extruders())
            if (m_config.activate_air_filtration.get_at(extruder.id()))
                complete_print_exhaust_fan_speed = std::max(complete_print_exhaust_fan_speed, m_config.complete_print_exhaust_fan_speed.get_at(extruder.id()));
        file.write(m_writer.set_exhaust_fan(complete_print_exhaust_fan_speed, true));
    }
    // adds tags for time estimators
    file.write_format(";%s\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Last_Line_M73_Placeholder).c_str());
    file.write_format("; EXECUTABLE_BLOCK_END\n\n");

    print.throw_if_canceled();

    // Get filament stats.
    file.write(DoExport::update_print_stats_and_format_filament_stats(
    	// Const inputs
        has_wipe_tower, print.wipe_tower_data(),
        m_writer.extruders(),
        // Modifies
        print.m_print_statistics));
    print.m_print_statistics.initial_tool = initial_extruder_id;
    {
        file.write_format("; total filament used [g] = %.2lf\n",
            print.m_print_statistics.total_weight);
        file.write_format("; total filament cost = %.2lf\n",
            print.m_print_statistics.total_cost);
        if (print.m_print_statistics.total_toolchanges > 0)
            file.write_format("; total filament change = %i\n",
                print.m_print_statistics.total_toolchanges);
        file.write_format("; total layers count = %i\n", m_layer_count);
        file.write_format(
            ";%s\n",
            GCodeProcessor::reserved_tag(
                GCodeProcessor::ETags::Estimated_Printing_Time_Placeholder)
            .c_str());
      file.write("\n");
      file.write("; CONFIG_BLOCK_START\n");
      std::string full_config;
      append_full_config(print, full_config);
      if (!full_config.empty())
        file.write(full_config);

      // SoftFever: write compatiple info
      int first_layer_bed_temperature = get_bed_temperature(0, true, print.config().curr_bed_type);
      file.write_format("; first_layer_bed_temperature = %d\n", first_layer_bed_temperature);
      file.write_format("; bed_shape = %s\n", print.full_print_config().opt_serialize("printable_area").c_str());
      file.write_format("; first_layer_temperature = %d\n", print.config().nozzle_temperature_initial_layer.get_at(0));
      file.write_format("; first_layer_height = %.3f\n", print.config().initial_layer_print_height.value);
        
        //SF TODO
//      file.write_format("; variable_layer_height = %d\n", print.ad.adaptive_layer_height ? 1 : 0);
   
      file.write("; CONFIG_BLOCK_END\n\n");

    }
    file.write("\n");

    print.throw_if_canceled();
}

//BBS
void GCode::check_placeholder_parser_failed()
{
    if (! m_placeholder_parser_integration.failed_templates.empty()) {
        // G-code export proceeded, but some of the PlaceholderParser substitutions failed.
        std::string msg = Slic3r::format(_(L("Failed to generate G-code for invalid custom G-code.\n\n")));
        for (const auto &name_and_error : m_placeholder_parser_integration.failed_templates)
            msg += name_and_error.first + " " + name_and_error.second + "\n";
        msg += Slic3r::format(_(L("Please check the custom G-code or use the default custom G-code.")));
        throw Slic3r::PlaceholderParserError(msg);
    }
}

// Process all layers of all objects (non-sequential mode) with a parallel pipeline:
// Generate G-code, run the filters (vase mode, cooling buffer), run the G-code analyser
// and export G-code into file.
void GCode::process_layers(
    const Print                                                         &print,
    const ToolOrdering                                                  &tool_ordering,
    const std::vector<const PrintInstance*>                             &print_object_instances_ordering,
    const std::vector<std::pair<coordf_t, std::vector<LayerToPrint>>>   &layers_to_print,
    GCodeOutputStream                                                   &output_stream)
{
    // Pellet screw law (Ginger), MVP stage: post-processing right after the CoolingBuffer, only with
    // GINGER_SCREW_LAW set (nullptr otherwise: the output is unchanged).
    std::unique_ptr<PelletScrewLaw> screw_law = PelletScrewLaw::create(print.config());
    if (screw_law) {
        if (print.extruders().size() > 1)
            throw Slic3r::RuntimeError("Pellet screw law: more than one extruder is used; the law models a single screw. "
                                       "Print with one filament or disable Filament > Screw law.");
        if (m_pressure_equalizer)
            m_pressure_equalizer->set_screw_law_stops(screw_law->params().mach.stop_travel_mm, screw_law->params().mach.stop_travel_counts_z);
    }
    // machine.stop_travel_counts_z: the law holds the end of each layer until the next one; a NOP layer at the end
    // releases the last one
    const bool law_hold = screw_law && screw_law->params().mach.stop_travel_counts_z;
    // The pipeline is variable: The vase mode filter is optional.
    size_t layer_to_print_idx = 0;
    const auto generator = tbb::make_filter<void, LayerResult>(slic3r_tbb_filtermode::serial_in_order,
        [this, &print, &tool_ordering, &print_object_instances_ordering, &layers_to_print, &layer_to_print_idx, law_hold](tbb::flow_control& fc) -> LayerResult {
            if (layer_to_print_idx >= layers_to_print.size()) {
                if (layer_to_print_idx == layers_to_print.size() + (m_pressure_equalizer ? 1 : 0) + (law_hold ? 1 : 0)) {
                    fc.stop();
                    return {};
                } else {
                    // Pressure equalizer need insert empty input. Because it returns one layer back.
                    // Insert NOP (no operation) layer;
                    ++layer_to_print_idx;
                    return LayerResult::make_nop_layer_result();
                }
            } else {
                const std::pair<coordf_t, std::vector<LayerToPrint>>& layer = layers_to_print[layer_to_print_idx++];
                const LayerTools& layer_tools = tool_ordering.tools_for_layer(layer.first);
                print.set_status(80, Slic3r::format(_(L("Generating G-code: layer %1%")), std::to_string(layer_to_print_idx)));
                if (m_wipe_tower && layer_tools.has_wipe_tower)
                    m_wipe_tower->next_layer();
                //BBS
                check_placeholder_parser_failed();
                print.throw_if_canceled();
                GCodeSPProfile::Scope sp_prof_layer(GCodeSPProfile::phLayer);
                return this->process_layer(print, layer.second, layer_tools, &layer == &layers_to_print.back(), &print_object_instances_ordering, size_t(-1));
            }
        });
    if (m_spiral_vase) {
        float nozzle_diameter  = EXTRUDER_CONFIG(nozzle_diameter);
        float max_xy_smoothing = m_config.get_abs_value("spiral_mode_max_xy_smoothing", nozzle_diameter);
        this->m_spiral_vase->set_max_xy_smoothing(max_xy_smoothing);
    }
    const auto spiral_mode = tbb::make_filter<LayerResult, LayerResult>(slic3r_tbb_filtermode::serial_in_order,
        [&spiral_mode = *this->m_spiral_vase.get(), &layers_to_print](LayerResult in) -> LayerResult {
        	if (in.nop_layer_result)
                return in;
                
            spiral_mode.enable(in.spiral_vase_enable);
            bool last_layer = in.layer_id == layers_to_print.size() - 1;
            return { spiral_mode.process_layer(std::move(in.gcode), last_layer), in.layer_id, in.spiral_vase_enable, in.cooling_buffer_flush};
        });
    const auto pressure_equalizer = tbb::make_filter<LayerResult, LayerResult>(slic3r_tbb_filtermode::serial_in_order,
        [pressure_equalizer = this->m_pressure_equalizer.get()](LayerResult in) -> LayerResult {
            GCodeSPProfile::Scope sp_prof_pe(GCodeSPProfile::phPressureEq);
            return pressure_equalizer->process_layer(std::move(in));
        });
    const auto cooling = tbb::make_filter<LayerResult, std::string>(slic3r_tbb_filtermode::serial_in_order,
        [&cooling_buffer = *this->m_cooling_buffer.get(), law = screw_law.get(), law_hold, &layers_to_print](LayerResult in) -> std::string {
            GCodeSPProfile::Scope sp_prof_cool(GCodeSPProfile::phCooling);
        	if (in.nop_layer_result)
                return law_hold ? law->process_layer(std::string(), false, false) : in.gcode;   // the law's held end of the print
            std::string out = cooling_buffer.process_layer(std::move(in.gcode), in.layer_id, in.cooling_buffer_flush);
            // a spiral vase layer that is not the last goes on in the next layer without a stop: one run for the law
            if (law != nullptr)
                out = law->process_layer(std::move(out), in.spiral_vase_enable && in.layer_id + 1 < layers_to_print.size(), law_hold);
            return out;
        });
    const auto pa_processor_filter = tbb::make_filter<std::string, std::string>(slic3r_tbb_filtermode::serial_in_order,
            [&pa_processor = *this->m_pa_processor](std::string in) -> std::string {
                GCodeSPProfile::Scope sp_prof_pa(GCodeSPProfile::phPAProc);
                return pa_processor.process_layer(std::move(in));
            }
        );
    
    const auto output = tbb::make_filter<std::string, void>(slic3r_tbb_filtermode::serial_in_order,
        [&output_stream](std::string s) { GCodeSPProfile::Scope sp_prof_out(GCodeSPProfile::phOutput); output_stream.write(s); }
    );

    const auto fan_mover = tbb::make_filter<std::string, std::string>(slic3r_tbb_filtermode::serial_in_order,
            [&fan_mover = this->m_fan_mover, &config = this->config(), &writer = this->m_writer](std::string in)->std::string {

        CNumericLocalesSetter locales_setter;

        if (config.fan_speedup_time.value != 0 || config.fan_kickstart.value > 0) {
            if (fan_mover.get() == nullptr)
                fan_mover.reset(new Slic3r::FanMover(
                    writer,
                    std::abs((float)config.fan_speedup_time.value),
                    config.fan_speedup_time.value > 0,
                    config.use_relative_e_distances.value,
                    config.fan_speedup_overhangs.value,
                    (float)config.fan_kickstart.value));
            //flush as it's a whole layer
            return fan_mover->process_gcode(in, true);
        }
        return in;
    });

    // The pipeline elements are joined using const references, thus no copying is performed.
    if (m_spiral_vase && m_pressure_equalizer)
        tbb::parallel_pipeline(12, generator & spiral_mode & pressure_equalizer & cooling & fan_mover & output);
    else if (m_spiral_vase)
    	tbb::parallel_pipeline(12, generator & spiral_mode & cooling & fan_mover & output);
    else if	(m_pressure_equalizer)
        tbb::parallel_pipeline(12, generator & pressure_equalizer & cooling & fan_mover & pa_processor_filter & output);
    else
    	tbb::parallel_pipeline(12, generator & cooling & fan_mover & pa_processor_filter & output);
    // Pellet screw law (Ginger), MVP stage
    if (screw_law != nullptr)
        screw_law->log_stats();
}

// Process all layers of a single object instance (sequential mode) with a parallel pipeline:
// Generate G-code, run the filters (vase mode, cooling buffer), run the G-code analyser
// and export G-code into file.
void GCode::process_layers(
    const Print                             &print,
    const ToolOrdering                      &tool_ordering,
    std::vector<LayerToPrint>                layers_to_print,
    const size_t                             single_object_idx,
    GCodeOutputStream                       &output_stream,
    // BBS
    const bool                               prime_extruder)
{
    // Pellet screw law (Ginger), machine.stop_travel_counts_z: the law holds the end of each layer until the next one;
    // a NOP layer at the end releases the last one
    const bool law_hold = m_screw_law_seq != nullptr && m_screw_law_seq->params().mach.stop_travel_counts_z;
    // The pipeline is variable: The vase mode filter is optional.
    size_t layer_to_print_idx = 0;
    const auto generator = tbb::make_filter<void, LayerResult>(slic3r_tbb_filtermode::serial_in_order,
        [this, &print, &tool_ordering, &layers_to_print, &layer_to_print_idx, single_object_idx, prime_extruder, law_hold](tbb::flow_control& fc) -> LayerResult {
            if (layer_to_print_idx >= layers_to_print.size()) {
                if (layer_to_print_idx == layers_to_print.size() + (m_pressure_equalizer ? 1 : 0) + (law_hold ? 1 : 0)) {
                    fc.stop();
                    return {};
                } else {
                    // Pressure equalizer need insert empty input. Because it returns one layer back.
                    // Insert NOP (no operation) layer;
                    ++layer_to_print_idx;
                    return LayerResult::make_nop_layer_result();
                }
            } else {
                LayerToPrint &layer = layers_to_print[layer_to_print_idx ++];
                print.set_status(80, Slic3r::format(_(L("Generating G-code: layer %1%")), std::to_string(layer_to_print_idx)));
                //BBS
                check_placeholder_parser_failed();
                print.throw_if_canceled();
                GCodeSPProfile::Scope sp_prof_layer(GCodeSPProfile::phLayer);
                return this->process_layer(print, { std::move(layer) }, tool_ordering.tools_for_layer(layer.print_z()), &layer == &layers_to_print.back(), nullptr, single_object_idx, prime_extruder);
            }
        });
    if (m_spiral_vase) {
        float nozzle_diameter  = EXTRUDER_CONFIG(nozzle_diameter);
        float max_xy_smoothing = m_config.get_abs_value("spiral_mode_max_xy_smoothing", nozzle_diameter);
        this->m_spiral_vase->set_max_xy_smoothing(max_xy_smoothing);
    }
    const auto spiral_mode = tbb::make_filter<LayerResult, LayerResult>(slic3r_tbb_filtermode::serial_in_order,
        [&spiral_mode = *this->m_spiral_vase.get(), &layers_to_print](LayerResult in)->LayerResult {
            if (in.nop_layer_result)
                return in;
            spiral_mode.enable(in.spiral_vase_enable);
            bool last_layer = in.layer_id == layers_to_print.size() - 1;
            return { spiral_mode.process_layer(std::move(in.gcode), last_layer), in.layer_id, in.spiral_vase_enable, in.cooling_buffer_flush };
        });
    const auto pressure_equalizer = tbb::make_filter<LayerResult, LayerResult>(slic3r_tbb_filtermode::serial_in_order,
        [pressure_equalizer = this->m_pressure_equalizer.get()](LayerResult in) -> LayerResult {
             GCodeSPProfile::Scope sp_prof_pe(GCodeSPProfile::phPressureEq);
            return pressure_equalizer->process_layer(std::move(in));
        });
    const auto cooling = tbb::make_filter<LayerResult, std::string>(slic3r_tbb_filtermode::serial_in_order,
        [&cooling_buffer = *this->m_cooling_buffer.get(), law = m_screw_law_seq, law_hold, &layers_to_print](LayerResult in)->std::string {
            if (in.nop_layer_result)
                return law_hold ? law->process_layer(std::string(), false, false) : in.gcode;   // the law's held end of the object
            GCodeSPProfile::Scope sp_prof_cool(GCodeSPProfile::phCooling);
            // Pellet screw law (Ginger): as in the by-layer pipeline, one law across the objects (_do_export)
            if (law != nullptr)
                return law->process_layer(cooling_buffer.process_layer(std::move(in.gcode), in.layer_id, in.cooling_buffer_flush),
                                          in.spiral_vase_enable && in.layer_id + 1 < layers_to_print.size(), law_hold);
            return cooling_buffer.process_layer(std::move(in.gcode), in.layer_id, in.cooling_buffer_flush);
        });
    const auto pa_processor_filter = tbb::make_filter<std::string, std::string>(slic3r_tbb_filtermode::serial_in_order,
        [&pa_processor = *this->m_pa_processor](std::string in) -> std::string {
            GCodeSPProfile::Scope sp_prof_pa(GCodeSPProfile::phPAProc);
            return pa_processor.process_layer(std::move(in));
        }
    );
    
    const auto output = tbb::make_filter<std::string, void>(slic3r_tbb_filtermode::serial_in_order,
        [&output_stream](std::string s) { GCodeSPProfile::Scope sp_prof_out(GCodeSPProfile::phOutput); output_stream.write(s); }
    );

    const auto fan_mover = tbb::make_filter<std::string, std::string>(slic3r_tbb_filtermode::serial_in_order,
        [&fan_mover = this->m_fan_mover, &config = this->config(), &writer = this->m_writer](std::string in)->std::string {

        if (config.fan_speedup_time.value != 0 || config.fan_kickstart.value > 0) {
            if (fan_mover.get() == nullptr)
                fan_mover.reset(new Slic3r::FanMover(
                    writer,
                    std::abs((float)config.fan_speedup_time.value),
                    config.fan_speedup_time.value > 0,
                    config.use_relative_e_distances.value,
                    config.fan_speedup_overhangs.value,
                    (float)config.fan_kickstart.value));
            //flush as it's a whole layer
            return fan_mover->process_gcode(in, true);
        }
        return in;
    });

    // The pipeline elements are joined using const references, thus no copying is performed.
    if (m_spiral_vase && m_pressure_equalizer)
        tbb::parallel_pipeline(12, generator & spiral_mode & pressure_equalizer & cooling & fan_mover & output);
    else if (m_spiral_vase)
    	tbb::parallel_pipeline(12, generator & spiral_mode & cooling & fan_mover & output);
    else if	(m_pressure_equalizer)
        tbb::parallel_pipeline(12, generator & pressure_equalizer & cooling & fan_mover & pa_processor_filter & output);
    else
    	tbb::parallel_pipeline(12, generator & cooling & fan_mover & pa_processor_filter & output);
}

std::string GCode::placeholder_parser_process(const std::string &name, const std::string &templ, unsigned int current_extruder_id, const DynamicConfig *config_override)
{
    // Orca: Added CMake config option since debug is rarely used in current workflow.
    // Also changed from throwing error immediately to storing messages till slicing is completed
    // to raise all errors at the same time.
#if ORCA_CHECK_GCODE_PLACEHOLDERS
    if (config_override) {
        const auto& custom_gcode_placeholders = custom_gcode_specific_placeholders();

        // 1-st check: custom G-code "name" have to be present in s_CustomGcodeSpecificPlaceholders;
        //if (custom_gcode_placeholders.count(name) > 0) {
        //    const auto& placeholders = custom_gcode_placeholders.at(name);
        if (auto it = custom_gcode_placeholders.find(name); it != custom_gcode_placeholders.end()) {
            const auto& placeholders = it->second;

            for (const std::string& key : config_override->keys()) {
                // 2-nd check: "key" have to be present in s_CustomGcodeSpecificPlaceholders for "name" custom G-code ;
                if (std::find(placeholders.begin(), placeholders.end(), key) == placeholders.end()) {
                    auto& vector = m_placeholder_error_messages[name + " - option not specified for custom gcode type (s_CustomGcodeSpecificPlaceholders)"];
                    if (std::find(vector.begin(), vector.end(), key) == vector.end())
                        vector.emplace_back(key);
                }
                // 3-rd check: "key" have to be present in CustomGcodeSpecificConfigDef for "key" placeholder;
                if (!custom_gcode_specific_config_def.has(key)) {
                    auto& vector = m_placeholder_error_messages[name + " - option has no definition (CustomGcodeSpecificConfigDef)"];
                    if (std::find(vector.begin(), vector.end(), key) == vector.end())
                        vector.emplace_back(key);
                }
            }
        }
        else {
            auto& vector = m_placeholder_error_messages[name + " - gcode type not found in s_CustomGcodeSpecificPlaceholders"];
            if (vector.empty())
                vector.emplace_back("");
        }
    }
#endif

PlaceholderParserIntegration &ppi = m_placeholder_parser_integration;
    try {
        ppi.update_from_gcodewriter(m_writer);
        std::string output = ppi.parser.process(templ, current_extruder_id, config_override, &ppi.output_config, &ppi.context);
        ppi.validate_output_vector_variables();

        if (const std::vector<double> &pos = ppi.opt_position->values; ppi.position != pos) {
            // Update G-code writer.
            m_writer.set_position({ pos[0], pos[1], pos[2] });
            this->set_last_pos(this->gcode_to_point({ pos[0], pos[1] }));
        }

        for (const Extruder &e : m_writer.extruders()) {
            unsigned int eid = e.id();
            assert(eid < ppi.num_extruders);
            if ( eid < ppi.num_extruders) {
                if (! m_writer.config.use_relative_e_distances && ! is_approx(ppi.e_position[eid], ppi.opt_e_position->values[eid]))
                    const_cast<Extruder&>(e).set_position(ppi.opt_e_position->values[eid]);
                if (! is_approx(ppi.e_retracted[eid], ppi.opt_e_retracted->values[eid]) || 
                    ! is_approx(ppi.e_restart_extra[eid], ppi.opt_e_restart_extra->values[eid]))
                    const_cast<Extruder&>(e).set_retracted(ppi.opt_e_retracted->values[eid], ppi.opt_e_restart_extra->values[eid]);
            }
        }

        return output;
    } 
    catch (std::runtime_error &err) 
    {
        // Collect the names of failed template substitutions for error reporting.
        auto it = ppi.failed_templates.find(name);
        if (it == ppi.failed_templates.end())
            // Only if there was no error reported for this template, store the first error message into the map to be reported.
            // We don't want to collect error message for each and every occurence of a single custom G-code section.
            ppi.failed_templates.insert(it, std::make_pair(name, std::string(err.what())));
        // Insert the macro error message into the G-code.
        return
            std::string("\n!!!!! Failed to process the custom G-code template ") + name + "\n" +
            err.what() +
            "!!!!! End of an error report for the custom G-code template " + name + "\n\n";
    }
}

// Parse the custom G-code, try to find mcode_set_temp_dont_wait and mcode_set_temp_and_wait or optionally G10 with temperature inside the custom G-code.
// Returns true if one of the temp commands are found, and try to parse the target temperature value into temp_out.
static bool custom_gcode_sets_temperature(const std::string &gcode, const int mcode_set_temp_dont_wait, const int mcode_set_temp_and_wait, const bool include_g10, int &temp_out)
{
    temp_out = -1;
    if (gcode.empty())
        return false;

    const char *ptr = gcode.data();
    bool temp_set_by_gcode = false;
    while (*ptr != 0) {
        // Skip whitespaces.
        for (; *ptr == ' ' || *ptr == '\t'; ++ ptr);
        if (*ptr == 'M' || // Line starts with 'M'. It is a machine command.
            (*ptr == 'G' && include_g10)) { // Only check for G10 if requested
            bool is_gcode = *ptr == 'G';
            ++ ptr;
            // Parse the M or G code value.
            char *endptr = nullptr;
            int mgcode = int(strtol(ptr, &endptr, 10));
            if (endptr != nullptr && endptr != ptr &&
                is_gcode ?
                    // G10 found
                    mgcode == 10 :
                    // M104/M109 or M140/M190 found.
                    (mgcode == mcode_set_temp_dont_wait || mgcode == mcode_set_temp_and_wait)) {
                ptr = endptr;
                if (! is_gcode)
                    // Let the caller know that the custom M-code sets the temperature.
                    temp_set_by_gcode = true;
                // Now try to parse the temperature value.
                // While not at the end of the line:
                while (strchr(";\r\n\0", *ptr) == nullptr) {
                    // Skip whitespaces.
                    for (; *ptr == ' ' || *ptr == '\t'; ++ ptr);
                    if (*ptr == 'S') {
                        // Skip whitespaces.
                        for (++ ptr; *ptr == ' ' || *ptr == '\t'; ++ ptr);
                        // Parse an int.
                        endptr = nullptr;
                        long temp_parsed = strtol(ptr, &endptr, 10);
                        if (endptr > ptr) {
                            ptr = endptr;
                            temp_out = temp_parsed;
                            // Let the caller know that the custom G-code sets the temperature
                            // Only do this after successfully parsing temperature since G10
                            // can be used for other reasons
                            temp_set_by_gcode = true;
                        }
                    } else {
                        // Skip this word.
                        for (; strchr(" \t;\r\n\0", *ptr) == nullptr; ++ ptr);
                    }
                }
            }
        }
        // Skip the rest of the line.
        for (; *ptr != 0 && *ptr != '\r' && *ptr != '\n'; ++ ptr);
        // Skip the end of line indicators.
        for (; *ptr == '\r' || *ptr == '\n'; ++ ptr);
    }
    return temp_set_by_gcode;
}

// Print the machine envelope G-code for the Marlin firmware based on the "machine_max_xxx" parameters.
// Do not process this piece of G-code by the time estimator, it already knows the values through another sources.
void GCode::print_machine_envelope(GCodeOutputStream &file, Print &print)
{
    const auto flavor = print.config().gcode_flavor.value;
    if ((flavor == gcfMarlinLegacy || flavor == gcfMarlinFirmware || flavor == gcfRepRapFirmware) &&
        print.config().emit_machine_limits_to_gcode.value == true) {
        int factor = flavor == gcfRepRapFirmware ? 60 : 1; // RRF M203 and M566 are in mm/min
        file.write_format("M201 X%d Y%d Z%d E%d\n",
            int(print.config().machine_max_acceleration_x.values.front() + 0.5),
            int(print.config().machine_max_acceleration_y.values.front() + 0.5),
            int(print.config().machine_max_acceleration_z.values.front() + 0.5),
            int(print.config().machine_max_acceleration_e.values.front() + 0.5));
        file.write_format("M203 X%d Y%d Z%d E%d\n",
            int(print.config().machine_max_speed_x.values.front() * factor + 0.5),
            int(print.config().machine_max_speed_y.values.front() * factor + 0.5),
            int(print.config().machine_max_speed_z.values.front() * factor + 0.5),
            int(print.config().machine_max_speed_e.values.front() * factor + 0.5));

        // Now M204 - acceleration. This one is quite hairy thanks to how Marlin guys care about
        // Legacy Marlin should export travel acceleration the same as printing acceleration.
        // MarlinFirmware has the two separated.
        int travel_acc = flavor == gcfMarlinLegacy
                       ? int(print.config().machine_max_acceleration_extruding.values.front() + 0.5)
                       : int(print.config().machine_max_acceleration_travel.values.front() + 0.5);
        if (flavor == gcfRepRapFirmware)
            file.write_format("M204 P%d T%d ; sets acceleration (P, T), mm/sec^2\n",
                int(print.config().machine_max_acceleration_extruding.values.front() + 0.5),
                travel_acc);
        else if (flavor == gcfMarlinFirmware)
            // New Marlin uses M204 P[print] R[retract] T[travel]
            file.write_format("M204 P%d R%d T%d ; sets acceleration (P, T) and retract acceleration (R), mm/sec^2\n",
                int(print.config().machine_max_acceleration_extruding.values.front() + 0.5),
                int(print.config().machine_max_acceleration_retracting.values.front() + 0.5),
                int(print.config().machine_max_acceleration_travel.values.front() + 0.5));
        else
            file.write_format("M204 P%d R%d T%d\n",
                int(print.config().machine_max_acceleration_extruding.values.front() + 0.5),
                int(print.config().machine_max_acceleration_retracting.values.front() + 0.5),
                travel_acc);

        assert(is_decimal_separator_point());
        file.write_format(flavor == gcfRepRapFirmware
            ? "M566 X%.2lf Y%.2lf Z%.2lf E%.2lf ; sets the jerk limits, mm/min\n"
            : "M205 X%.2lf Y%.2lf Z%.2lf E%.2lf ; sets the jerk limits, mm/sec\n",
            print.config().machine_max_jerk_x.values.front() * factor,
            print.config().machine_max_jerk_y.values.front() * factor,
            print.config().machine_max_jerk_z.values.front() * factor,
            print.config().machine_max_jerk_e.values.front() * factor);

        // New Marlin uses M205 J[mm] for junction deviation (only apply if it is > 0)
        file.write_format(writer().set_junction_deviation(config().machine_max_junction_deviation.values.front()).c_str());
    }
}

// BBS
int GCode::get_bed_temperature(const int extruder_id, const bool is_first_layer, const BedType bed_type) const
{
    std::string bed_temp_key = is_first_layer ? get_bed_temp_1st_layer_key(bed_type) : get_bed_temp_key(bed_type);
    const ConfigOptionInts* bed_temp_opt = m_config.option<ConfigOptionInts>(bed_temp_key);
    return bed_temp_opt->get_at(extruder_id);
}


// Write 1st layer bed temperatures into the G-code.
// Only do that if the start G-code does not already contain any M-code controlling an extruder temperature.
// M140 - Set Extruder Temperature
// M190 - Set Extruder Temperature and Wait
void GCode::_print_first_layer_bed_temperature(GCodeOutputStream &file, Print &print, const std::string &gcode, unsigned int first_printing_extruder_id, bool wait)
{
    // Initial bed temperature based on the first extruder.
    // BBS
    std::vector<int> temps_per_bed;
    int bed_temp = get_bed_temperature(first_printing_extruder_id, true, print.config().curr_bed_type);

    // Is the bed temperature set by the provided custom G-code?
    int  temp_by_gcode     = -1;
    bool temp_set_by_gcode = custom_gcode_sets_temperature(gcode, 140, 190, false, temp_by_gcode);
    // BBS
#if 0
    if (temp_set_by_gcode && temp_by_gcode >= 0 && temp_by_gcode < 1000)
        temp = temp_by_gcode;
#endif

    // Always call m_writer.set_bed_temperature() so it will set the internal "current" state of the bed temp as if
    // the custom start G-code emited these.
    std::string set_temp_gcode = m_writer.set_bed_temperature(bed_temp, wait);
    if (! temp_set_by_gcode)
        file.write(set_temp_gcode);
}

// Write 1st layer extruder temperatures into the G-code.
// Only do that if the start G-code does not already contain any M-code controlling an extruder temperature.
// M104 - Set Extruder Temperature
// M109 - Set Extruder Temperature and Wait
// RepRapFirmware: G10 Sxx
void GCode::_print_first_layer_extruder_temperatures(GCodeOutputStream &file, Print &print, const std::string &gcode, unsigned int first_printing_extruder_id, bool wait)
{
    // Is the bed temperature set by the provided custom G-code?
    int  temp_by_gcode = -1;
    bool include_g10   = print.config().gcode_flavor == gcfRepRapFirmware;
    if (custom_gcode_sets_temperature(gcode, 104, 109, include_g10, temp_by_gcode)) {
        // Set the extruder temperature at m_writer, but throw away the generated G-code as it will be written with the custom G-code.
        int temp = print.config().nozzle_temperature_initial_layer.get_at(first_printing_extruder_id);
        if (temp_by_gcode >= 0 && temp_by_gcode < 1000)
            temp = temp_by_gcode;
        m_writer.set_temperature(temp, wait, first_printing_extruder_id);
    } else {
        // Custom G-code does not set the extruder temperature. Do it now.
        if (print.config().single_extruder_multi_material.value) {
            if (print.config().multi_zone.value) {
                // Set temperature foreach zone in multi-zone mode
                for (int zone = print.config().multi_zone_number.value; zone > 0; zone--) {
                    std::string key = "multi_zone_" + std::to_string(zone) + "_temperature";
                    // TODO: change this switch with something smart
                    int temperature = 0;
                    switch (zone) {
                    case 1: temperature = print.config().multi_zone_1_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    case 2: temperature = print.config().multi_zone_2_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    case 3: temperature = print.config().multi_zone_3_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    case 4: temperature = print.config().multi_zone_4_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    case 5: temperature = print.config().multi_zone_5_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    case 6: temperature = print.config().multi_zone_6_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    case 7: temperature = print.config().multi_zone_7_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    case 8: temperature = print.config().multi_zone_8_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    case 9: temperature = print.config().multi_zone_9_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    case 10: temperature = print.config().multi_zone_10_initial_layer.get_at(first_printing_extruder_id);
                        break;
                    }

                    if (temperature > 0)
                        file.write(m_writer.set_temperature(temperature, wait, first_printing_extruder_id, zone));
                }
            }
            else {
            // Set temperature of the first printing extruder only.
            int temp = print.config().nozzle_temperature_initial_layer.get_at(first_printing_extruder_id);
            if (temp > 0)
                file.write(m_writer.set_temperature(temp, wait, first_printing_extruder_id));
            }
        } else {
            // Set temperatures of all the printing extruders.
            for (unsigned int tool_id : print.extruders()) {
                int temp = print.config().nozzle_temperature_initial_layer.get_at(tool_id);
                if (m_ooze_prevention.enable && tool_id != first_printing_extruder_id) {
                    if (print.config().idle_temperature.get_at(tool_id) == 0)
                        temp += print.config().standby_temperature_delta.value;
                    else
                        temp = print.config().idle_temperature.get_at(tool_id);
                }
                if (temp > 0)
                    file.write(m_writer.set_temperature(temp, wait, tool_id));
            }
        }
    }
}

inline GCode::ObjectByExtruder& object_by_extruder(
    std::map<unsigned int, std::vector<GCode::ObjectByExtruder>> &by_extruder,
    unsigned int                                                  extruder_id,
    size_t                                                        object_idx,
    size_t                                                        num_objects)
{
    std::vector<GCode::ObjectByExtruder> &objects_by_extruder = by_extruder[extruder_id];
    if (objects_by_extruder.empty())
        objects_by_extruder.assign(num_objects, GCode::ObjectByExtruder());
    return objects_by_extruder[object_idx];
}

inline std::vector<GCode::ObjectByExtruder::Island>& object_islands_by_extruder(
    std::map<unsigned int, std::vector<GCode::ObjectByExtruder>>  &by_extruder,
    unsigned int                                                   extruder_id,
    size_t                                                         object_idx,
    size_t                                                         num_objects,
    size_t                                                         num_islands)
{
    std::vector<GCode::ObjectByExtruder::Island> &islands = object_by_extruder(by_extruder, extruder_id, object_idx, num_objects).islands;
    if (islands.empty())
        islands.assign(num_islands, GCode::ObjectByExtruder::Island());
    return islands;
}

std::vector<GCode::InstanceToPrint> GCode::sort_print_object_instances(
    std::vector<GCode::ObjectByExtruder> 		&objects_by_extruder,
    const std::vector<LayerToPrint> 			&layers,
    // Ordering must be defined for normal (non-sequential print).
    const std::vector<const PrintInstance*> 	*ordering,
    // For sequential print, the instance of the object to be printing has to be defined.
    const size_t                     		 	 single_object_instance_idx)
{
    std::vector<InstanceToPrint> out;

    if (ordering == nullptr) {
        // Sequential print, single object is being printed.
        for (ObjectByExtruder &object_by_extruder : objects_by_extruder) {
            const size_t       layer_id     = &object_by_extruder - objects_by_extruder.data();
            //BBS:add the support of shared print object
            const PrintObject *print_object = layers[layer_id].original_object;
            //const PrintObject *print_object = layers[layer_id].object();
            if (print_object)
                out.emplace_back(object_by_extruder, layer_id, *print_object, single_object_instance_idx, print_object->instances()[single_object_instance_idx].model_instance->get_labeled_id());
        }
    } else {
        // Create mapping from PrintObject* to ObjectByExtruder*.
        std::vector<std::pair<const PrintObject*, ObjectByExtruder*>> sorted;
        sorted.reserve(objects_by_extruder.size());
        for (ObjectByExtruder &object_by_extruder : objects_by_extruder) {
            const size_t       layer_id     = &object_by_extruder - objects_by_extruder.data();
            //BBS:add the support of shared print object
            const PrintObject *print_object = layers[layer_id].original_object;
            //const PrintObject *print_object = layers[layer_id].object();
            if (print_object)
                sorted.emplace_back(print_object, &object_by_extruder);
        }
        std::sort(sorted.begin(), sorted.end());

        if (! sorted.empty()) {
            out.reserve(sorted.size());
            for (const PrintInstance *instance : *ordering) {
                const PrintObject &print_object = *instance->print_object;
                //BBS:add the support of shared print object
                //const PrintObject* print_obj_ptr = &print_object;
                //if (print_object.get_shared_object())
                //    print_obj_ptr = print_object.get_shared_object();
                std::pair<const PrintObject*, ObjectByExtruder*> key(&print_object, nullptr);
                auto it = std::lower_bound(sorted.begin(), sorted.end(), key);
                if (it != sorted.end() && it->first == &print_object)
                    // ObjectByExtruder for this PrintObject was found.
                    out.emplace_back(*it->second, it->second - objects_by_extruder.data(), print_object, instance - print_object.instances().data(), instance->model_instance->get_labeled_id());
            }
        }
    }
    return out;
}

namespace ProcessLayer
{

    static std::string emit_custom_gcode_per_print_z(
        GCode                                                   &gcodegen,
        const CustomGCode::Item 								*custom_gcode,
        unsigned int                                             current_extruder_id,
        // ID of the first extruder printing this layer.
        unsigned int                                             first_extruder_id,
        const PrintConfig                                       &config)
    {
        std::string gcode;
        // BBS
        bool single_filament_print = config.filament_diameter.size() == 1;

        if (custom_gcode != nullptr) {
            // Extruder switches are processed by LayerTools, they should be filtered out.
            assert(custom_gcode->type != CustomGCode::ToolChange);

            CustomGCode::Type   gcode_type = custom_gcode->type;
            bool  				color_change = gcode_type == CustomGCode::ColorChange;
            bool 				tool_change = gcode_type == CustomGCode::ToolChange;
            // Tool Change is applied as Color Change for a single extruder printer only.
            assert(!tool_change || single_filament_print);

            std::string pause_print_msg;
            int m600_extruder_before_layer = -1;
            if (color_change && custom_gcode->extruder > 0)
                m600_extruder_before_layer = custom_gcode->extruder - 1;
            else if (gcode_type == CustomGCode::PausePrint)
                pause_print_msg = custom_gcode->extra;
            //BBS: inserting color gcode is removed
#if 0
            // we should add or not colorprint_change in respect to nozzle_diameter count instead of really used extruders count
            if (color_change || tool_change)
            {
                assert(m600_extruder_before_layer >= 0);
                // Color Change or Tool Change as Color Change.
                // add tag for processor
                gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Color_Change) + ",T" + std::to_string(m600_extruder_before_layer) + "," + custom_gcode->color + "\n";

                if (!single_filament_print && m600_extruder_before_layer >= 0 && first_extruder_id != (unsigned)m600_extruder_before_layer
                    // && !MMU1
                    ) {
                    //! FIXME_in_fw show message during print pause
                    DynamicConfig cfg;
                    cfg.set_key_value("color_change_extruder", new ConfigOptionInt(m600_extruder_before_layer));
                    gcode += gcodegen.placeholder_parser_process("machine_pause_gcode", config.machine_pause_gcode, current_extruder_id, &cfg);
                    gcode += "\n";
                    gcode += "M117 Change filament for Extruder " + std::to_string(m600_extruder_before_layer) + "\n";
                }
                else {
                    gcode += gcodegen.placeholder_parser_process("color_change_gcode", config.color_change_gcode, current_extruder_id);
                    gcode += "\n";
                    //FIXME Tell G-code writer that M600 filled the extruder, thus the G-code writer shall reset the extruder to unretracted state after
                    // return from M600. Thus the G-code generated by the following line is ignored.
                    // see GH issue #6362
                    gcodegen.writer().unretract();
                }
            }
            else {
#endif
                if (gcode_type == CustomGCode::PausePrint) // Pause print
                {
                    // add tag for processor
                    gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Pause_Print) + "\n";
                    //! FIXME_in_fw show message during print pause
                    //if (!pause_print_msg.empty())
                    //    gcode += "M117 " + pause_print_msg + "\n";
                    gcode += gcodegen.placeholder_parser_process("machine_pause_gcode", config.machine_pause_gcode, current_extruder_id) + "\n";
                }
                else {
                    // add tag for processor
                    gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Custom_Code) + "\n";
                    if (gcode_type == CustomGCode::Template)    // Template Custom Gcode
                        gcode += gcodegen.placeholder_parser_process("template_custom_gcode", config.template_custom_gcode, current_extruder_id);
                    else                                        // custom Gcode
                        gcode += custom_gcode->extra;

                }
                gcode += "\n";
#if 0
            }
#endif
        }

        return gcode;
    }
} // namespace ProcessLayer

namespace Skirt {
    static void skirt_loops_per_extruder_all_printing(const Print &print, const ExtrusionEntityCollection &skirt, const LayerTools &layer_tools, std::map<unsigned int, std::pair<size_t, size_t>> &skirt_loops_per_extruder_out)
    {
        // Prime all extruders printing over the 1st layer over the skirt lines.
        size_t n_loops = skirt.entities.size();
        size_t n_tools = layer_tools.extruders.size();
        size_t lines_per_extruder = (n_loops + n_tools - 1) / n_tools;

        // BBS. Extrude skirt with first extruder if min_skirt_length is zero
        //ORCA: Always extrude skirt with first extruder, independantly of if the minimum skirt length is zero or not. The code below
        // is left as a placeholder for when a multiextruder support is implemented. Then we will need to extrude the skirt loops for each extruder.
        //const PrintConfig &config = print.config();
        //if (config.min_skirt_length.value < EPSILON) {
            skirt_loops_per_extruder_out[layer_tools.extruders.front()] = std::pair<size_t, size_t>(0, n_loops);
        //} else {
        //    for (size_t i = 0; i < n_loops; i += lines_per_extruder)
        //        skirt_loops_per_extruder_out[layer_tools.extruders[i / lines_per_extruder]] = std::pair<size_t, size_t>(i, std::min(i + lines_per_extruder, n_loops));
        //}
    }

    static std::map<unsigned int, std::pair<size_t, size_t>> make_skirt_loops_per_extruder_1st_layer(
        const Print             				&print,
        const ExtrusionEntityCollection &skirt,
        const LayerTools                		&layer_tools,
        // Heights (print_z) at which the skirt has already been extruded.
        std::vector<coordf_t>  			    	&skirt_done)
    {
        // Extrude skirt at the print_z of the raft layers and normal object layers
        // not at the print_z of the interlaced support material layers.
        std::map<unsigned int, std::pair<size_t, size_t>> skirt_loops_per_extruder_out;
        //For sequential print, the following test may fail when extruding the 2nd and other objects.
        // assert(skirt_done.empty());
        if (skirt_done.empty() && print.has_skirt() && ! skirt.entities.empty() && layer_tools.has_skirt) {
            skirt_loops_per_extruder_all_printing(print, skirt, layer_tools, skirt_loops_per_extruder_out);
            skirt_done.emplace_back(layer_tools.print_z);
        }
        return skirt_loops_per_extruder_out;
    }

    static std::map<unsigned int, std::pair<size_t, size_t>> make_skirt_loops_per_extruder_other_layers(
        const Print 							&print,
        const ExtrusionEntityCollection     &skirt,
        const LayerTools                		&layer_tools,
        // Heights (print_z) at which the skirt has already been extruded.
        std::vector<coordf_t>			    	&skirt_done)
    {
        // Extrude skirt at the print_z of the raft layers and normal object layers
        // not at the print_z of the interlaced support material layers.
        std::map<unsigned int, std::pair<size_t, size_t>> skirt_loops_per_extruder_out;
        if (print.has_skirt() && ! skirt.entities.empty() && layer_tools.has_skirt &&
            // Not enough skirt layers printed yet.
            //FIXME infinite or high skirt does not make sense for sequential print!
            (skirt_done.size() < (size_t)print.config().skirt_height.value || print.has_infinite_skirt())) {
            bool valid = ! skirt_done.empty() && skirt_done.back() < layer_tools.print_z - EPSILON;
            assert(valid);
            // This print_z has not been extruded yet (sequential print)
            // FIXME: The skirt_done should not be empty at this point. The check is a workaround
            if (valid) {
#if 0
                // Prime just the first printing extruder. This is original Slic3r's implementation.
                skirt_loops_per_extruder_out[layer_tools.extruders.front()] = std::pair<size_t, size_t>(0, print.config().skirt_loops.value);
#else
                // Prime all extruders planned for this layer, see
                skirt_loops_per_extruder_all_printing(print, skirt, layer_tools, skirt_loops_per_extruder_out);
#endif
                assert(!skirt_done.empty());
                skirt_done.emplace_back(layer_tools.print_z);
            }
        }
        return skirt_loops_per_extruder_out;
    }

    static Point find_start_point(ExtrusionLoop& loop, float start_angle) {
        coord_t min_x = std::numeric_limits<coord_t>::max();
        coord_t max_x = std::numeric_limits<coord_t>::min();
        coord_t min_y = min_x;
        coord_t max_y = max_x;

        Points pts;
        loop.collect_points(pts);
        for (Point pt: pts) {
            if (pt.x() < min_x)
                min_x = pt.x();
            else if (pt.x() > max_x)
                max_x = pt.x();
            if (pt.y() < min_y)
                min_y = pt.y();
            else if (pt.y() > max_y)
                max_y = pt.y();
        }

        Point center((min_x + max_x)/2., (min_y + max_y)/2.);
        double r       = center.distance_to(Point(min_x, min_y));
        double deg     = start_angle * PI / 180;
        double shift_x = r * std::cos(deg);
        double shift_y = r * std::sin(deg);
        return Point(center.x()+shift_x, center.y() + shift_y);
    }

} // namespace Skirt

// Orca: Klipper can't parse object names with spaces and other spetical characters
std::string sanitize_instance_name(const std::string& name) {
    // Replace sequences of non-word characters with an underscore
    std::string result = std::regex_replace(name, std::regex("[ !@#$%^&*()=+\\[\\]{};:\",']+"), "_");
    // Remove leading and trailing underscores
    if (!result.empty() && result.front() == '_') {
        result.erase(result.begin());
    }
    if (!result.empty() && result.back() == '_') {
        result.erase(result.end() - 1);
    }

    return result;
}

inline std::string get_instance_name(const PrintObject *object, size_t inst_id) {
    auto obj_name = sanitize_instance_name(object->model_object()->name);
    auto name = (boost::format("%1%_id_%2%_copy_%3%") % obj_name % object->get_id() % inst_id).str();
    return sanitize_instance_name(name);
}

inline std::string get_instance_name(const PrintObject *object, const PrintInstance &inst) {
    return get_instance_name(object, inst.id);
}

std::string GCode::generate_skirt(const Print &print,
        const ExtrusionEntityCollection &skirt,
        const Point& offset,
        const float skirt_start_angle,
        const LayerTools &layer_tools,
        const Layer& layer,
        unsigned int extruder_id)
{
    
    bool first_layer = (layer.id() == 0 && abs(layer.bottom_z()) < EPSILON);
    std::string gcode;
    // Extrude skirt at the print_z of the raft layers and normal object layers
    // not at the print_z of the interlaced support material layers.
    // Map from extruder ID to <begin, end> index of skirt loops to be extruded with that extruder.
    std::map<unsigned int, std::pair<size_t, size_t>> skirt_loops_per_extruder;
    skirt_loops_per_extruder = first_layer ?
        Skirt::make_skirt_loops_per_extruder_1st_layer(print, skirt, layer_tools, m_skirt_done) :
        Skirt::make_skirt_loops_per_extruder_other_layers(print, skirt, layer_tools, m_skirt_done);

    if (auto loops_it = skirt_loops_per_extruder.find(extruder_id); loops_it != skirt_loops_per_extruder.end()) {
        const std::pair<size_t, size_t> loops = loops_it->second;
       
        set_origin(unscaled(offset));

        m_avoid_crossing_perimeters.use_external_mp();
        Flow layer_skirt_flow = print.skirt_flow().with_height(float(m_skirt_done.back() - (m_skirt_done.size() == 1 ? 0. : m_skirt_done[m_skirt_done.size() - 2])));
        double mm3_per_mm = layer_skirt_flow.mm3_per_mm();
        // Decide where to start looping:
        // - If it’s the first layer or if we do NOT want a single-wall skirt/draft shield,
        //   start from loops.first (all loops).
        // - Otherwise, if single_loop_draft_shield == true (and not the first layer),
        //   start from loops.second - 1 (just one loop).
        const size_t start_idx = (first_layer || !print.m_config.single_loop_draft_shield)
                                 ? loops.first
                                 : (loops.second - 1);

        // Loop over the skirt loops and extrude
        for (size_t i = start_idx; i < loops.second; ++i) {
            // Adjust flow according to this layer's layer height.
            ExtrusionLoop loop = *dynamic_cast<const ExtrusionLoop*>(skirt.entities[i]);
            for (ExtrusionPath &path : loop.paths) {
                path.height = layer_skirt_flow.height();
                path.mm3_per_mm = mm3_per_mm;
            }

            //FIXME using the support_speed of the 1st object printed.
            if (first_layer && i==loops.first) {
                //set skirt start point location
                const Point desired_start_point = Skirt::find_start_point(loop, skirt_start_angle);
                gcode += this->extrude_loop(loop, "skirt", m_config.support_speed.value, {}, &desired_start_point);
            }
            else
                gcode += this->extrude_loop(loop, "skirt", m_config.support_speed.value);

            // If we only want a single wall on non-first layers, break now
            if (!first_layer && print.m_config.single_loop_draft_shield) {
                break;
            }
        }
        m_avoid_crossing_perimeters.use_external_mp(false);
        // Allow a straight travel move to the first object point if this is the first layer (but don't in next layers).
        if (first_layer && loops.first == 0)
            m_avoid_crossing_perimeters.disable_once();
    }
    return gcode;
}

// Order islands into a short OPEN travel tour that begins at `start` (the current nozzle position).
// Each island is described by a set of candidate points (`cand[i]`, a downsampled cloud of its
// extrusion points) so the tour cost uses the real NEAREST APPROACH to each island, not a blurred
// centroid (a centroid mis-orders large/elongated or interlocking islands). Greedy nearest-neighbour
// seed picks, at each step, the unvisited island whose closest candidate is nearest to the current
// point and enters there; a 2-opt pass over the chosen entry points then refines the open tour.
// Islands used to print in fixed construction order, which made every layer jump back across the whole
// part (the same long diagonal repeated on every layer). Fills `entry[i]` = the entry point chosen for
// island i (used to orient the wall seam / look-ahead). Returns a permutation of [0, cand.size()).
// Ginger (2026-09-07, figure plate 3, layer 214): `next_pts` = punti del layer SOPRA. Il tour
// delle isole paga anche il salto dall'ultima isola al punto piu' vicino del layer sopra (e' il
// prossimo cambio layer): l'isola che sparisce al layer dopo va stampata per prima, non per
// ultima (prima: 175 mm per andarci + 176 mm di cambio layer per tornare).
static std::vector<size_t> order_islands_tour(const std::vector<std::vector<Point>> &cand, const Point &start, std::vector<Point> &entry, const std::vector<Point> *next_pts = nullptr)
{
    const size_t n = cand.size();
    entry.assign(n, start);
    std::vector<size_t> order;
    order.reserve(n);
    if (n == 0)
        return order;
    // Peso > 1: a parita' di metri (l'isola che sparisce costa un salto in piu' comunque, dentro
    // il layer o al cambio) meglio pagarlo dentro il layer: "il cambio layer e' la cosa piu'
    // delicata". GINGER_SP_CHANGE_W, default 1.5.
    static const double change_w = SinglePathEnv::get().change_w;
    auto term = [&](const Point &p) -> double {
        if (next_pts == nullptr || next_pts->empty()) return 0.;
        double best = std::numeric_limits<double>::max();
        for (const Point &q : *next_pts) best = std::min(best, (q - p).cast<double>().norm());
        return change_w * best;
    };

    auto nearest_in = [](const std::vector<Point> &pts, const Point &p, double &d2_out) -> Point {
        double best = std::numeric_limits<double>::max();
        Point  bp   = pts.empty() ? p : pts.front();
        for (const Point &q : pts) {
            double d = (q - p).cast<double>().squaredNorm();
            if (d < best) { best = d; bp = q; }
        }
        d2_out = pts.empty() ? std::numeric_limits<double>::max() : best;
        return bp;
    };

    // Greedy nearest-neighbour seed over the real candidate points.
    std::vector<char> used(n, 0);
    Point cur = start;
    for (size_t k = 0; k < n; ++k) {
        size_t best = 0;
        double bd   = std::numeric_limits<double>::max();
        Point  be   = cur;
        for (size_t i = 0; i < n; ++i)
            if (! used[i]) {
                double d;
                Point  e = nearest_in(cand[i], cur, d);
                if (d < bd) { bd = d; best = i; be = e; }
            }
        used[best]   = 1;
        entry[best]  = be;
        order.push_back(best);
        cur = be;
    }

    // 2-opt over the chosen entry points, open tour anchored at `start` (cap to bound the cost);
    // the tail pays the distance to the next layer (`term`).
    if (n >= 2 && n <= 256) {
        auto dist = [](const Point &a, const Point &b) { return std::sqrt((a - b).cast<double>().squaredNorm()); };
        bool improved = true;
        int  guard    = 0;
        while (improved && guard++ < 1000) {
            improved = false;
            for (size_t i = 0; i + 1 < n && ! improved; ++i)
                for (size_t j = i + 1; j < n; ++j) {
                    const Point &A = (i == 0) ? start : entry[order[i - 1]];
                    const Point &B = entry[order[i]];
                    const Point &C = entry[order[j]];
                    const bool   has_succ = j + 1 < n;
                    const Point &D = has_succ ? entry[order[j + 1]] : C;
                    double before = dist(A, B) + (has_succ ? dist(C, D) : term(C));
                    double after  = dist(A, C) + (has_succ ? dist(B, D) : term(B));
                    if (after + SCALED_EPSILON < before) {
                        std::reverse(order.begin() + i, order.begin() + j + 1);
                        improved = true;
                    }
                }
        }
    }
    return order;
}

// Ginger: swept value -> properly typed option for the keys applied to GCode::m_config.
// wipe_speed is FloatOrPercent in the profile (% of travel speed); the sweep always
// sets an absolute mm/s value. wipe_distance is per-extruder, one value covers all.
static ConfigOption *sweep_gcode_config_option(const std::string &key, double value)
{
    if (key == "wipe_speed")
        return new ConfigOptionFloatOrPercent(value, false);
    return new ConfigOptionFloats{value};
}

// Ginger: per-object Parameter Sweep - bring every swept parameter back to its profile
// value: writer and gcode-config parameters are restored directly (their profile value
// is remembered the first time the key is seen, before anything overrode it), screw-law
// knobs through the returned ";_ERS_SWEEP default" tag (empty when none is swept).
std::string GCode::restore_swept_defaults(const Print &print)
{
    bool need_law_reset = false;
    for (const Calib_Params &p : print.calib_params()) {
        if (calib_is_law_param(p.sweep_param)) {
            need_law_reset = true;
            continue;
        }
        const bool is_writer = calib_is_writer_param(p.sweep_param);
        if (!is_writer && !calib_is_gcode_param(p.sweep_param))
            continue;
        auto it = m_sweep_writer_defaults.find(p.sweep_param);
        if (it == m_sweep_writer_defaults.end()) {
            const ConfigOption *opt = is_writer ? writer().config.option(p.sweep_param) :
                                                  m_config.option(p.sweep_param);
            if (opt == nullptr)
                continue;
            it = m_sweep_writer_defaults.emplace(p.sweep_param, std::unique_ptr<ConfigOption>(opt->clone())).first;
        }
        DynamicConfig cfg;
        cfg.set_key_value(p.sweep_param, it->second->clone());
        if (is_writer)
            writer().config.apply(cfg);
        else {
            m_config.apply(cfg);
            m_sweep_gcode_overrides.erase(p.sweep_param);
        }
    }
    return need_law_reset ? std::string(";_ERS_SWEEP default\n") : std::string();
}

// Ginger: per-object Parameter Sweep. Called at each object change inside a layer:
// activates the object's swept value (writer parameters directly, screw-law knobs via a
// ;_ERS_SWEEP tag consumed by the PelletScrewLaw stage) and restores the profile values
// for objects that have no sweep of their own - a previous instance in the same layer
// may have left another object's value active.
std::string GCode::apply_per_object_sweep(const Print &print, const PrintObject &print_object)
{
    const ModelObject *model_object = print_object.model_object();
    const int obj_id = int(model_object->id().id);
    const Calib_Params *cp = print.calib_params_for_object(obj_id);

    std::string gcode = this->restore_swept_defaults(print);

    if (cp != nullptr) {
        // Automatic step (step <= 0): span the sweep over THIS object's own layers,
        // so objects of different heights each cover the full start..end range.
        // The layer index must be OBJECT-LOCAL (m_layer->id()), not the plate-global
        // m_layer_index: in sequential mode (or for any object whose first layer is not
        // plate layer 0) the global counter keeps accumulating, so start + step*global
        // would overshoot immediately and clamp the whole object to `end`.
        const int obj_layer_idx = m_layer != nullptr ? int(m_layer->id()) : m_layer_index;
        const double value = calib_sweep_value_for_layer(*cp, obj_layer_idx, print_object.layer_count());
        char valbuf[64];
        snprintf(valbuf, sizeof(valbuf), "%g", value);
        if (calib_is_writer_param(cp->sweep_param) || calib_is_gcode_param(cp->sweep_param)) {
            DynamicConfig cfg;
            if (calib_is_writer_param(cp->sweep_param)) {
                cfg.set_key_value(cp->sweep_param, new ConfigOptionFloats{value});
                writer().config.apply(cfg);
            } else {
                cfg.set_key_value(cp->sweep_param, sweep_gcode_config_option(cp->sweep_param, value));
                m_config.apply(cfg);
                // set_key_value: a bare DynamicConfig has no option definitions, so
                // apply() could not create the key.
                m_sweep_gcode_overrides.set_key_value(cp->sweep_param, sweep_gcode_config_option(cp->sweep_param, value));
            }
            gcode += std::string("; Calib_Param_Sweep: layer: ") + std::to_string(obj_layer_idx) +
                     ", object: " + model_object->name + ", " + cp->sweep_param + ": " + valbuf + "\n";
        } else if (calib_is_law_param(cp->sweep_param)) {
            // After the "default" reset from above: the tag sets only this object's knob, the
            // other one must not keep the value swept by the previous object of the layer.
            gcode += std::string("; Calib_Param_Sweep: layer: ") + std::to_string(obj_layer_idx) + ", object: " +
                    model_object->name + ", " + cp->sweep_param + ": " + valbuf + "\n" +
                    ";_ERS_SWEEP obj=" + std::to_string(obj_id) + " " + cp->sweep_param + "=" + valbuf + "\n";
        }
    }
    return gcode;
}

// first_point() / last_point() of a collection follow entities.front() / back() down to a path. An
// empty collection on either chain (tree support leaves some) has no end points: the single-path
// router must not take it as a unit, or asking for its ends reads past an empty vector.
static bool sp_entity_has_ends(const ExtrusionEntity *e)
{
    const auto *c = dynamic_cast<const ExtrusionEntityCollection *>(e);
    return c == nullptr ||
           (! c->entities.empty() && sp_entity_has_ends(c->entities.front()) && sp_entity_has_ends(c->entities.back()));
}
// Appends `e` if it has end points, otherwise the parts of it that do: empty collections drop out,
// every extrusion stays.
static void sp_append_entities_with_ends(const ExtrusionEntity *e, std::vector<const ExtrusionEntity *> &out)
{
    if (sp_entity_has_ends(e))
        out.push_back(e);
    else if (const auto *c = dynamic_cast<const ExtrusionEntityCollection *>(e))
        for (const ExtrusionEntity *ch : c->entities)
            sp_append_entities_with_ends(ch, out);
}

// In sequential mode, process_layer is called once per each object and its copy,
// therefore layers will contain a single entry and single_object_instance_idx will point to the copy of the object.
// In non-sequential mode, process_layer is called per each print_z height with all object and support layers accumulated.
// For multi-material prints, this routine minimizes extruder switches by gathering extruder specific extrusion paths
// and performing the extruder specific extrusions together.
LayerResult GCode::process_layer(
    const Print                    			&print,
    // Set of object & print layers of the same PrintObject and with the same print_z.
    const std::vector<LayerToPrint> 		&layers,
    const LayerTools        		        &layer_tools,
    const bool                               last_layer,
    // Pairs of PrintObject index and its instance index.
    const std::vector<const PrintInstance*> *ordering,
    // If set to size_t(-1), then print all copies of all objects.
    // Otherwise print a single copy of a single object.
    const size_t                     		 single_object_instance_idx,
    // BBS
    const bool                               prime_extruder)
{
    assert(! layers.empty());
    // Either printing all copies of all objects, or just a single copy of a single object.
    assert(single_object_instance_idx == size_t(-1) || layers.size() == 1);

    // First object, support and raft layer, if available.
    const Layer         *object_layer  = nullptr;
    const SupportLayer  *support_layer = nullptr;
    const SupportLayer  *raft_layer    = nullptr;
    for (const LayerToPrint &l : layers) {
        if (l.object_layer && ! object_layer)
            object_layer = l.object_layer;
        if (l.support_layer) {
            if (! support_layer)
                support_layer = l.support_layer;
            if (! raft_layer && support_layer->id() < support_layer->object()->slicing_parameters().raft_layers())
                raft_layer = support_layer;
        }
    }

    const Layer* layer_ptr = nullptr;
    if (object_layer != nullptr)
        layer_ptr = object_layer;
    else if (support_layer != nullptr)
        layer_ptr = support_layer;
    const Layer& layer = *layer_ptr;
    LayerResult   result { {}, layer.id(), false, last_layer };
    if (layer_tools.extruders.empty())
        // Nothing to extrude.
        return result;

    // Extract 1st object_layer and support_layer of this set of layers with an equal print_z.
    coordf_t             print_z       = layer.print_z;
    //BBS: using layer id to judge whether the layer is first layer is wrong. Because if the normal
    //support is attached above the object, and support layers has independent layer height, then the lowest support
    //interface layer id is 0.
    bool                 first_layer   = (layer.id() == 0 && abs(layer.bottom_z()) < EPSILON);
    m_writer.set_is_first_layer(first_layer);
    unsigned int         first_extruder_id = layer_tools.extruders.front();

    // Initialize config with the 1st object to be printed at this layer.
    m_config.apply(layer.object()->config(), true);

    // Check whether it is possible to apply the spiral vase logic for this layer.
    // Just a reminder: A spiral vase mode is allowed for a single object, single material print only.
    m_enable_loop_clipping = true;
    if (m_spiral_vase && layers.size() == 1 && support_layer == nullptr) {
        bool enable = (layer.id() > 0 || !print.has_brim()) && (layer.id() >= (size_t)print.config().skirt_height.value && ! print.has_infinite_skirt());
        if (enable) {
            for (const LayerRegion *layer_region : layer.regions())
                if (size_t(layer_region->region().config().bottom_shell_layers.value) > layer.id() ||
                    layer_region->perimeters.items_count() > 1u ||
                    layer_region->fills.items_count() > 0) {
                    enable = false;
                    break;
                }
        }
        result.spiral_vase_enable = enable;
        // If we're going to apply spiralvase to this layer, disable loop clipping.
        m_enable_loop_clipping = !enable;
    }

    std::string gcode;
    assert(is_decimal_separator_point()); // for the sprintfs

    // add tag for processor
    gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change) + "\n";
    // export layer z
    char buf[64];
    sprintf(buf, ";Z:%g\n", print_z);
    gcode += buf;
    // export layer height
    float height = first_layer ? static_cast<float>(print_z) : static_cast<float>(print_z) - m_last_layer_z;
    sprintf(buf, ";%s%g\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Height).c_str(), height);
    gcode += buf;
    // update caches
    m_last_layer_z = static_cast<float>(print_z);
    m_max_layer_z  = std::max(m_max_layer_z, m_last_layer_z);
    m_last_height = height;

    // Set new layer - this will change Z and force a retraction if retract_when_changing_layer is enabled.
    if (! m_config.before_layer_change_gcode.value.empty()) {
        DynamicConfig config;
        config.set_key_value("layer_num",   new ConfigOptionInt(m_layer_index + 1));
        config.set_key_value("layer_z",     new ConfigOptionFloat(print_z));
        config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
        gcode += this->placeholder_parser_process("before_layer_change_gcode",
            print.config().before_layer_change_gcode.value, m_writer.extruder()->id(), &config)
            + "\n";
    }

    PrinterStructure printer_structure           = m_config.printer_structure.value;
    bool need_insert_timelapse_gcode_for_traditional = false;
    if (printer_structure == PrinterStructure::psI3 &&
        !m_spiral_vase &&
        (!m_wipe_tower || !m_wipe_tower->enable_timelapse_print()) &&
        print.config().print_sequence == PrintSequence::ByLayer) {
        need_insert_timelapse_gcode_for_traditional = true;
    }
    bool has_insert_timelapse_gcode = false;
    bool has_wipe_tower             = (layer_tools.has_wipe_tower && m_wipe_tower);

    auto insert_timelapse_gcode = [this, print_z, &print]() -> std::string {
        std::string gcode_res;
        if (!m_config.time_lapse_gcode.value.empty()) {
            DynamicConfig config;
            config.set_key_value("layer_num", new ConfigOptionInt(m_layer_index));
            config.set_key_value("layer_z", new ConfigOptionFloat(print_z));
            config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
            gcode_res = this->placeholder_parser_process("timelapse_gcode", print.config().time_lapse_gcode.value, m_writer.extruder()->id(), &config) + "\n";
        }
        return gcode_res;
    };

    // BBS: don't use lazy_raise when enable spiral vase
    gcode += this->change_layer(print_z);  // this will increase m_layer_index
    m_layer = &layer;
    m_object_layer_over_raft = false;
 
    if (!m_config.time_lapse_gcode.value.empty()) {
        DynamicConfig config;
        config.set_key_value("layer_num", new ConfigOptionInt(m_layer_index));
        config.set_key_value("layer_z", new ConfigOptionFloat(print_z));
        config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
        gcode += this->placeholder_parser_process("timelapse_gcode", print.config().time_lapse_gcode.value, m_writer.extruder()->id(),
                                                    &config) +
                    "\n";
    }

    if (! m_config.layer_change_gcode.value.empty()) {
        DynamicConfig config;
        config.set_key_value("layer_num", new ConfigOptionInt(m_layer_index));
        config.set_key_value("layer_z",   new ConfigOptionFloat(print_z));
        gcode += this->placeholder_parser_process("layer_change_gcode",
            print.config().layer_change_gcode.value, m_writer.extruder()->id(), &config)
            + "\n";
        config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
    }
    //BBS: set layer time fan speed after layer change gcode
    gcode += ";_SET_FAN_SPEED_CHANGING_LAYER\n";

    // Ginger: layer-specific calibration G-code. Upstream removed the stock calibration
    // towers (PA/temp/VFA/retraction/input-shaping); the per-layer Parameter Sweep is
    // Ginger's own calibration and stays. Writer / gcode-config parameters are applied here;
    // the screw-law knobs are passed to the PelletScrewLaw stage with a ;_ERS_SWEEP tag.
    // Per-object sweeps are applied at each object change instead (see
    // apply_per_object_sweep()); at the layer change we only reset the swept parameters
    // to the profile values, so skirt/brim/wipe tower printed before the first object
    // never inherit the previous object's swept value.
    if (print.calib_mode() == CalibMode::Calib_Param_Sweep) {
        if (const Calib_Params *cp = print.global_calib_params(); cp != nullptr) {
            if (calib_is_writer_param(cp->sweep_param) || calib_is_gcode_param(cp->sweep_param)) {
                const double value = calib_sweep_value_for_layer(*cp, m_layer_index, size_t(m_layer_count));
                DynamicConfig _cfg;
                if (calib_is_writer_param(cp->sweep_param)) {
                    _cfg.set_key_value(cp->sweep_param, new ConfigOptionFloats{value});
                    writer().config.apply(_cfg);
                } else {
                    _cfg.set_key_value(cp->sweep_param, sweep_gcode_config_option(cp->sweep_param, value));
                    m_config.apply(_cfg);
                    // set_key_value: a bare DynamicConfig has no option definitions, so
                    // apply() could not create the key.
                    m_sweep_gcode_overrides.set_key_value(cp->sweep_param, sweep_gcode_config_option(cp->sweep_param, value));
                }
                sprintf(buf, "; Calib_Param_Sweep: layer: %d, %s: %g\n", m_layer_index, cp->sweep_param.c_str(), value);
                gcode += buf;
            } else if (calib_is_law_param(cp->sweep_param)) {
                const double value = calib_sweep_value_for_layer(*cp, m_layer_index, size_t(m_layer_count));
                sprintf(buf, "; Calib_Param_Sweep: layer: %d, %s: %g\n;_ERS_SWEEP %s=%g\n", m_layer_index,
                        cp->sweep_param.c_str(), value, cp->sweep_param.c_str(), value);
                gcode += buf;
            }
        } else {
            gcode += this->restore_swept_defaults(print);
        }
    }

    //BBS
    if (first_layer) {
        // Orca: we don't need to optimize the Klipper as only set once
        if (m_config.default_acceleration.value > 0 && m_config.initial_layer_acceleration.value > 0) {
            gcode += m_writer.set_print_acceleration((unsigned int)floor(m_config.initial_layer_acceleration.value + 0.5));
        }

        if (m_config.default_jerk.value > 0 && m_config.initial_layer_jerk.value > 0) {
            gcode += m_writer.set_jerk_xy(m_config.initial_layer_jerk.value);
        }

        if (m_writer.get_gcode_flavor() == gcfMarlinFirmware && m_config.default_junction_deviation.value > 0) {
            gcode += m_writer.set_junction_deviation(m_config.default_junction_deviation.value);
        }
    }

    if (! first_layer && ! m_second_layer_things_done) {
      // Reset acceleration at sencond layer
      // Orca: only set once, don't need to call set_accel_and_jerk
      if (m_config.default_acceleration.value > 0 && m_config.initial_layer_acceleration.value > 0) {
        gcode += m_writer.set_print_acceleration((unsigned int) floor(m_config.default_acceleration.value + 0.5));
      }

      if (m_config.default_jerk.value > 0 && m_config.initial_layer_jerk.value > 0) {
        gcode += m_writer.set_jerk_xy(m_config.default_jerk.value);
      }

        if (print.config().multi_zone.value) {
        // Transition from 1st to 2nd layer. Adjust nozzle temperatures as prescribed by the nozzle dependent
        // nozzle_temperature_initial_layer vs. temperature settings.
            for (const Extruder& extruder : m_writer.extruders()) {
                if ((print.config().single_extruder_multi_material.value || m_ooze_prevention.enable) &&
                    extruder.id() != m_writer.extruder()->id())
                    // In single extruder multi material mode, set the temperature for the current extruder only.
                    continue;

                // Set temperature foreach zone in multi-zone mode
                for (int zone = print.config().multi_zone_number.value; zone > 0; zone--) {
                    std::string key = "multi_zone_" + std::to_string(zone) + "_temperature";
                    // TODO: change this switch with something smart
                    int temperature                = 0;
                    int temperature_initaial_layer = 0;
                    switch (zone) {
                    case 1:
                        temperature                = print.config().multi_zone_1_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_1_initial_layer.get_at(extruder.id());
                        break;
                    case 2:
                        temperature                = print.config().multi_zone_2_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_2_initial_layer.get_at(extruder.id());
                        break;
                    case 3:
                        temperature                = print.config().multi_zone_3_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_3_initial_layer.get_at(extruder.id());
                        break;
                    case 4:
                        temperature                = print.config().multi_zone_4_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_4_initial_layer.get_at(extruder.id());
                        break;
                    case 5:
                        temperature                = print.config().multi_zone_5_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_5_initial_layer.get_at(extruder.id());
                        break;
                    case 6:
                        temperature                = print.config().multi_zone_6_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_6_initial_layer.get_at(extruder.id());
                        break;
                    case 7:
                        temperature                = print.config().multi_zone_7_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_7_initial_layer.get_at(extruder.id());
                        break;
                    case 8:
                        temperature                = print.config().multi_zone_8_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_8_initial_layer.get_at(extruder.id());
                        break;
                    case 9:
                        temperature                = print.config().multi_zone_9_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_9_initial_layer.get_at(extruder.id());
                        break;
                    case 10:
                        temperature                = print.config().multi_zone_10_temperature.get_at(extruder.id());
                        temperature_initaial_layer = print.config().multi_zone_10_initial_layer.get_at(extruder.id());
                        break;
                    }

                    if (temperature > 0 && temperature != temperature_initaial_layer)
                        gcode += m_writer.set_temperature(temperature, false, extruder.id(), zone);
                }
            }
        } 
        else {
            // Transition from 1st to 2nd layer. Adjust nozzle temperatures as prescribed by the nozzle dependent
            // nozzle_temperature_initial_layer vs. temperature settings.
            for (const Extruder& extruder : m_writer.extruders()) {
            if ((print.config().single_extruder_multi_material.value || m_ooze_prevention.enable) &&
                extruder.id() != m_writer.extruder()->id())
                // In single extruder multi material mode, set the temperature for the current extruder only.
                continue;
            int temperature = print.config().nozzle_temperature.get_at(extruder.id());
            if (temperature > 0 && temperature != print.config().nozzle_temperature_initial_layer.get_at(extruder.id()))
                gcode += m_writer.set_temperature(temperature, false, extruder.id());
        }
        }

        // BBS
        int bed_temp = get_bed_temperature(first_extruder_id, false, print.config().curr_bed_type);
        gcode += m_writer.set_bed_temperature(bed_temp);
        // Mark the temperature transition from 1st to 2nd layer to be finished.
        m_second_layer_things_done = true;
    }

    if (single_object_instance_idx == size_t(-1)) {
        // Normal (non-sequential) print.
        gcode += ProcessLayer::emit_custom_gcode_per_print_z(*this, layer_tools.custom_gcode, m_writer.extruder()->id(), first_extruder_id, print.config());
    }

    // BBS: get next extruder according to flush and soluble
    auto get_next_extruder = [&](int current_extruder,const std::vector<unsigned int>&extruders) {
        std::vector<float> flush_matrix(cast<float>(m_config.flush_volumes_matrix.values));
        const unsigned int number_of_extruders = (unsigned int)(sqrt(flush_matrix.size()) + EPSILON);
        // Extract purging volumes for each extruder pair:
        std::vector<std::vector<float>> wipe_volumes;
        for (unsigned int i = 0; i < number_of_extruders; ++i)
            wipe_volumes.push_back(std::vector<float>(flush_matrix.begin() + i * number_of_extruders, flush_matrix.begin() + (i + 1) * number_of_extruders));
        unsigned int next_extruder = current_extruder;
        float min_flush = std::numeric_limits<float>::max();
        for (auto extruder_id : extruders) {
            if (print.config().filament_soluble.get_at(extruder_id) || extruder_id == current_extruder)
                continue;
            if (wipe_volumes[current_extruder][extruder_id] < min_flush) {
                next_extruder = extruder_id;
                min_flush = wipe_volumes[current_extruder][extruder_id];
            }
        }
        return next_extruder;
    };
    
    for (const auto &layer_to_print : layers) {
        if (layer_to_print.object_layer) {
            const auto& regions = layer_to_print.object_layer->regions();
            const bool  enable_overhang_speed = std::any_of(regions.begin(), regions.end(), [](const LayerRegion* r) {
                return r->has_extrusions() && r->region().config().enable_overhang_speed;
            });
            if (enable_overhang_speed) {
                // Ginger: one support per object layer, the strictest asked by its regions
                OverhangMeasuredOn wall_support = omoOutline;
                for (const LayerRegion *r : regions)
                    if (r->has_extrusions() && r->region().config().enable_overhang_speed)
                        wall_support = std::max(wall_support, r->region().config().overhang_measured_on.value);
                m_extrusion_quality_estimator.prepare_for_new_layer(layer_to_print.original_object,
                                                                    layer_to_print.object_layer, wall_support);
            }
        }
    }

    // Group extrusions by an extruder, then by an object, an island and a region.
    std::map<unsigned int, std::vector<ObjectByExtruder>> by_extruder;
    bool is_anything_overridden = const_cast<LayerTools&>(layer_tools).wiping_extrusions().is_anything_overridden();
    for (const LayerToPrint &layer_to_print : layers) {
        if (layer_to_print.support_layer != nullptr) {
            const SupportLayer &support_layer = *layer_to_print.support_layer;
            const PrintObject& object = *layer_to_print.original_object;
            if (! support_layer.support_fills.entities.empty()) {
                ExtrusionRole   role               = support_layer.support_fills.role();
                bool            has_support        = role == erMixed || role == erSupportMaterial || role == erSupportTransition;
                bool            has_interface      = role == erMixed || role == erSupportMaterialInterface;
                // Extruder ID of the support base. -1 if "don't care".
                unsigned int    support_extruder   = object.config().support_filament.value - 1;
                // Shall the support be printed with the active extruder, preferably with non-soluble, to avoid tool changes?
                bool            support_dontcare   = object.config().support_filament.value == 0;
                // Extruder ID of the support interface. -1 if "don't care".
                unsigned int    interface_extruder = object.config().support_interface_filament.value - 1;
                // Shall the support interface be printed with the active extruder, preferably with non-soluble, to avoid tool changes?
                bool            interface_dontcare = object.config().support_interface_filament.value == 0;

                // BBS: apply wiping overridden extruders
                WipingExtrusions& wiping_extrusions = const_cast<LayerTools&>(layer_tools).wiping_extrusions();
                if (support_dontcare) {
                    int extruder_override = wiping_extrusions.get_support_extruder_overrides(&object);
                    if (extruder_override >= 0) {
                        support_extruder = extruder_override;
                        support_dontcare = false;
                    }
                }

                if (interface_dontcare) {
                    int extruder_override = wiping_extrusions.get_support_interface_extruder_overrides(&object);
                    if (extruder_override >= 0) {
                        interface_extruder = extruder_override;
                        interface_dontcare = false;
                    }
                }

                // BBS: try to print support base with a filament other than interface filament
                if (support_dontcare && !interface_dontcare) {
                    unsigned int dontcare_extruder = first_extruder_id;
                    for (unsigned int extruder_id : layer_tools.extruders) {
                        if (print.config().filament_soluble.get_at(extruder_id))
                            continue;

                        //BBS: now we don't consider interface filament used in other object
                        if (extruder_id == interface_extruder)
                            continue;

                        dontcare_extruder = extruder_id;
                        break;
                    }
                #if 0
                    //BBS: not found a suitable extruder in current layer ,dontcare_extruider==first_extruder_id==interface_extruder
                    if (dontcare_extruder == interface_extruder && (object.config().support_interface_not_for_body && object.config().support_interface_filament.value!=0)) {
                        // BBS : get a suitable extruder from other layer
                        auto all_extruders = print.extruders();
                        dontcare_extruder = get_next_extruder(dontcare_extruder, all_extruders);
                    }
                #endif

                    if (support_dontcare)
                        support_extruder = dontcare_extruder;
                }
                else if (support_dontcare || interface_dontcare) {
                    // Some support will be printed with "don't care" material, preferably non-soluble.
                    // Is the current extruder assigned a soluble filament?
                    unsigned int dontcare_extruder = first_extruder_id;
                    if (print.config().filament_soluble.get_at(dontcare_extruder)) {
                        // The last extruder printed on the previous layer extrudes soluble filament.
                        // Try to find a non-soluble extruder on the same layer.
                        for (unsigned int extruder_id : layer_tools.extruders)
                            if (! print.config().filament_soluble.get_at(extruder_id)) {
                                dontcare_extruder = extruder_id;
                                break;
                            }
                    }
                    if (support_dontcare)
                        support_extruder = dontcare_extruder;
                    if (interface_dontcare)
                        interface_extruder = dontcare_extruder;
                }
                // Both the support and the support interface are printed with the same extruder, therefore
                // the interface may be interleaved with the support base.
                bool single_extruder = ! has_support || support_extruder == interface_extruder;
                // Assign an extruder to the base.
                ObjectByExtruder &obj = object_by_extruder(by_extruder, has_support ? support_extruder : interface_extruder, &layer_to_print - layers.data(), layers.size());
                obj.support = &support_layer.support_fills;
                obj.support_extrusion_role = single_extruder ? erMixed : erSupportMaterial;
                if (! single_extruder && has_interface) {
                    ObjectByExtruder &obj_interface = object_by_extruder(by_extruder, interface_extruder, &layer_to_print - layers.data(), layers.size());
                    obj_interface.support = &support_layer.support_fills;
                    obj_interface.support_extrusion_role = erSupportMaterialInterface;
                }
            }
        }

        if (layer_to_print.object_layer != nullptr) {
            const Layer &layer = *layer_to_print.object_layer;
            // We now define a strategy for building perimeters and fills. The separation
            // between regions doesn't matter in terms of printing order, as we follow
            // another logic instead:
            // - we group all extrusions by extruder so that we minimize toolchanges
            // - we start from the last used extruder
            // - for each extruder, we group extrusions by island
            // - for each island, we extrude perimeters first, unless user set the infill_first
            //   option
            // (Still, we have to keep track of regions because we need to apply their config)
            size_t n_slices = layer.lslices.size();
            const std::vector<BoundingBox> &layer_surface_bboxes = layer.lslices_bboxes;
            // Traverse the slices in an increasing order of bounding box size, so that the islands inside another islands are tested first,
            // so we can just test a point inside ExPolygon::contour and we may skip testing the holes.
            std::vector<size_t> slices_test_order;
            slices_test_order.reserve(n_slices);
            for (size_t i = 0; i < n_slices; ++ i)
                slices_test_order.emplace_back(i);
            std::sort(slices_test_order.begin(), slices_test_order.end(), [&layer_surface_bboxes](size_t i, size_t j) {
                const Vec2d s1 = layer_surface_bboxes[i].size().cast<double>();
                const Vec2d s2 = layer_surface_bboxes[j].size().cast<double>();
                return s1.x() * s1.y() < s2.x() * s2.y();
            });
            auto point_inside_surface = [&layer, &layer_surface_bboxes](const size_t i, const Point &point) {
                const BoundingBox &bbox = layer_surface_bboxes[i];
                return point(0) >= bbox.min(0) && point(0) < bbox.max(0) &&
                       point(1) >= bbox.min(1) && point(1) < bbox.max(1) &&
                       layer.lslices[i].contour.contains(point);
            };

            for (size_t region_id = 0; region_id < layer.regions().size(); ++ region_id) {
                const LayerRegion *layerm = layer.regions()[region_id];
                if (layerm == nullptr)
                    continue;
                // PrintObjects own the PrintRegions, thus the pointer to PrintRegion would be unique to a PrintObject, they would not
                // identify the content of PrintRegion accross the whole print uniquely. Translate to a Print specific PrintRegion.
                const PrintRegion &region = print.get_print_region(layerm->region().print_region_id());

                // Now we must process perimeters and infills and create islands of extrusions in by_region std::map.
                // It is also necessary to save which extrusions are part of MM wiping and which are not.
                // The process is almost the same for perimeters and infills - we will do it in a cycle that repeats twice:
                std::vector<unsigned int> printing_extruders;
                for (const ObjectByExtruder::Island::Region::Type entity_type : { ObjectByExtruder::Island::Region::INFILL, ObjectByExtruder::Island::Region::PERIMETERS }) {
                    for (const ExtrusionEntity *ee : (entity_type == ObjectByExtruder::Island::Region::INFILL) ? layerm->fills.entities : layerm->perimeters.entities) {
                        // extrusions represents infill or perimeter extrusions of a single island.
                        assert(dynamic_cast<const ExtrusionEntityCollection*>(ee) != nullptr);
                        const auto *extrusions = static_cast<const ExtrusionEntityCollection*>(ee);
                        if (extrusions->entities.empty()) // This shouldn't happen but first_point() would fail.
                            continue;

                        // This extrusion is part of certain Region, which tells us which extruder should be used for it:
                        int correct_extruder_id = layer_tools.extruder(*extrusions, region);

                        // Let's recover vector of extruder overrides:
                        const WipingExtrusions::ExtruderPerCopy *entity_overrides = nullptr;
                        if (! layer_tools.has_extruder(correct_extruder_id)) {
                            // this entity is not overridden, but its extruder is not in layer_tools - we'll print it
                            // by last extruder on this layer (could happen e.g. when a wiping object is taller than others - dontcare extruders are eradicated from layer_tools)
                            correct_extruder_id = layer_tools.extruders.back();
                        }
                        printing_extruders.clear();
                        if (is_anything_overridden) {
                            entity_overrides = const_cast<LayerTools&>(layer_tools).wiping_extrusions().get_extruder_overrides(extrusions, layer_to_print.original_object, correct_extruder_id, layer_to_print.object()->instances().size());
                            if (entity_overrides == nullptr) {
                                printing_extruders.emplace_back(correct_extruder_id);
                            } else {
                                printing_extruders.reserve(entity_overrides->size());
                                for (int extruder : *entity_overrides)
                                    printing_extruders.emplace_back(extruder >= 0 ?
                                        // at least one copy is overridden to use this extruder
                                        extruder :
                                        // at least one copy would normally be printed with this extruder (see get_extruder_overrides function for explanation)
                                        static_cast<unsigned int>(- extruder - 1));
                                Slic3r::sort_remove_duplicates(printing_extruders);
                            }
                        } else
                            printing_extruders.emplace_back(correct_extruder_id);

                        // Now we must add this extrusion into the by_extruder map, once for each extruder that will print it:
                        for (unsigned int extruder : printing_extruders)
                        {
                            std::vector<ObjectByExtruder::Island> &islands = object_islands_by_extruder(
                                by_extruder,
                                extruder,
                                &layer_to_print - layers.data(),
                                layers.size(), n_slices+1);
                            for (size_t i = 0; i <= n_slices; ++ i) {
                                bool   last = i == n_slices;
                                size_t island_idx = last ? n_slices : slices_test_order[i];
                                if (// extrusions->first_point does not fit inside any slice
                                    last ||
                                    // extrusions->first_point fits inside ith slice
                                    point_inside_surface(island_idx, extrusions->first_point())) {
                                    if (islands[island_idx].by_region.empty())
                                        islands[island_idx].by_region.assign(print.num_print_regions(), ObjectByExtruder::Island::Region());
                                    islands[island_idx].by_region[region.print_region_id()].append(entity_type, extrusions, entity_overrides);
                                    break;
                                }
                            }
                        }
                    }
                }
            } // for regions
        }
    } // for objects

    if (m_wipe_tower)
        m_wipe_tower->set_is_first_print(true);

    // Extrude the skirt, brim, support, perimeters, infill ordered by the extruders.
    for (unsigned int extruder_id : layer_tools.extruders)
    {
        if (print.config().skirt_type == stCombined && !print.skirt().empty())
            gcode += generate_skirt(print, print.skirt(), Point(0, 0), layer.object()->config().skirt_start_angle, layer_tools, layer,
                                    extruder_id);

        std::string gcode_toolchange;
        if (has_wipe_tower) {
            if (!m_wipe_tower->is_empty_wipe_tower_gcode(*this, extruder_id, extruder_id == layer_tools.extruders.back())) {
                if (need_insert_timelapse_gcode_for_traditional && !has_insert_timelapse_gcode) {
                    gcode += this->retract(false, false, LiftType::NormalLift);
                    m_writer.add_object_change_labels(gcode);

                    std::string timepals_gcode = insert_timelapse_gcode();
                    if(!timepals_gcode.empty()){
                    gcode += timepals_gcode;
                    m_writer.set_current_position_clear(false);
                    //BBS: check whether custom gcode changes the z position. Update if changed
                    double temp_z_after_timepals_gcode;
                    if (GCodeProcessor::get_last_z_from_gcode(timepals_gcode, temp_z_after_timepals_gcode)) {
                        Vec3d pos = m_writer.get_position();
                        pos(2) = temp_z_after_timepals_gcode;
                        m_writer.set_position(pos);
                    }
                    }
                    has_insert_timelapse_gcode = true;
                }
                gcode_toolchange = m_wipe_tower->tool_change(*this, extruder_id, extruder_id == layer_tools.extruders.back());
            }
        } else {
            gcode_toolchange = this->set_extruder(extruder_id, print_z);
        }
        if (!gcode_toolchange.empty()) {
            // Disable vase mode for layers that has toolchange
            result.spiral_vase_enable = false;
        }
        gcode += std::move(gcode_toolchange);

        // let analyzer tag generator aware of a role type change
        if (layer_tools.has_wipe_tower && m_wipe_tower)
            m_last_processor_extrusion_role = erWipeTower;

        auto objects_by_extruder_it = by_extruder.find(extruder_id);
        if (objects_by_extruder_it == by_extruder.end())
            continue;

        // BBS: ordering instances by extruder
        std::vector<InstanceToPrint> instances_to_print;
        bool has_prime_tower = print.config().enable_prime_tower
            && print.extruders().size() > 1
            && ((print.config().print_sequence == PrintSequence::ByLayer && print.config().print_order == PrintOrder::Default)
                || (print.config().print_sequence == PrintSequence::ByObject && print.objects().size() == 1));
        if (has_prime_tower) {
            int plate_idx = print.get_plate_index();
            Point wt_pos(print.config().wipe_tower_x.get_at(plate_idx), print.config().wipe_tower_y.get_at(plate_idx));

            std::vector<GCode::ObjectByExtruder>& objects_by_extruder = objects_by_extruder_it->second;
            std::vector<const PrintObject*> print_objects;
            for (int obj_idx = 0; obj_idx < objects_by_extruder.size(); obj_idx++) {
                auto& object_by_extruder = objects_by_extruder[obj_idx];
                if (object_by_extruder.islands.empty() && (object_by_extruder.support == nullptr || object_by_extruder.support->empty()))
                    continue;

                print_objects.push_back(print.get_object(obj_idx));
            }

            std::vector<const PrintInstance*> new_ordering = chain_print_object_instances(print_objects, &wt_pos);
            std::reverse(new_ordering.begin(), new_ordering.end());
            instances_to_print = sort_print_object_instances(objects_by_extruder_it->second, layers, &new_ordering, single_object_instance_idx);
        }
        else {
            instances_to_print = sort_print_object_instances(objects_by_extruder_it->second, layers, ordering, single_object_instance_idx);
        }

        // BBS
        if (print.config().skirt_type == stPerObject &&
            print.config().print_sequence == PrintSequence::ByObject &&
            !layer.object()->object_skirt().empty() &&
            ((layer.id() < print.config().skirt_height || print.config().draft_shield == DraftShield::dsEnabled))
           )
        {
            for (InstanceToPrint& instance_to_print : instances_to_print) {
                
                if (instance_to_print.print_object.object_skirt().empty())
                    continue;
                
                if (this->m_objSupportsWithBrim.find(instance_to_print.print_object.id()) != this->m_objSupportsWithBrim.end() &&
                    print.m_supportBrimMap.at(instance_to_print.print_object.id()).entities.size() > 0)
                    continue;

                if (this->m_objsWithBrim.find(instance_to_print.print_object.id()) != this->m_objsWithBrim.end() &&
                    print.m_brimMap.at(instance_to_print.print_object.id()).entities.size() > 0)
                    continue;
                if (first_layer)
                    m_skirt_done.clear();

                if (layer.id() == 1 && m_skirt_done.size() > 1)
                    m_skirt_done.erase(m_skirt_done.begin()+1,m_skirt_done.end());

                const Point& offset = instance_to_print.print_object.instances()[instance_to_print.instance_id].shift;
                gcode += generate_skirt(print, instance_to_print.print_object.object_skirt(), offset, instance_to_print.print_object.config().skirt_start_angle, layer_tools, layer, extruder_id);
            }
        }

        // We are almost ready to print. However, we must go through all the objects twice to print the the overridden extrusions first (infill/perimeter wiping feature):
        std::vector<ObjectByExtruder::Island::Region> by_region_per_copy_cache;
        for (int print_wipe_extrusions = is_anything_overridden; print_wipe_extrusions>=0; --print_wipe_extrusions) {
            if (is_anything_overridden && print_wipe_extrusions == 0)
                gcode+="; PURGING FINISHED\n";

            for (InstanceToPrint &instance_to_print : instances_to_print) {
                if (print.config().skirt_type == stPerObject && 
                    !instance_to_print.print_object.object_skirt().empty() &&
                    print.config().print_sequence == PrintSequence::ByLayer
                    &&
                    (layer.id() < print.config().skirt_height || print.config().draft_shield == DraftShield::dsEnabled))
                {
                    if (first_layer)
                        m_skirt_done.clear();
                    const Point& offset = instance_to_print.print_object.instances()[instance_to_print.instance_id].shift;
                    gcode += generate_skirt(print, instance_to_print.print_object.object_skirt(), offset, instance_to_print.print_object.config().skirt_start_angle, layer_tools, layer, extruder_id);
                    if (instances_to_print.size() > 1 && &instance_to_print != &*(instances_to_print.end() - 1))
                        m_skirt_done.pop_back();
                }
                
                const auto& inst = instance_to_print.print_object.instances()[instance_to_print.instance_id];
                const LayerToPrint &layer_to_print = layers[instance_to_print.layer_id];
                // To control print speed of the 1st object layer printed over raft interface.
                bool object_layer_over_raft = layer_to_print.object_layer && layer_to_print.object_layer->id() > 0 &&
                    instance_to_print.print_object.slicing_parameters().raft_layers() == layer_to_print.object_layer->id();
                m_config.apply(instance_to_print.print_object.config(), true);
                m_layer = layer_to_print.layer();
                m_object_layer_over_raft = object_layer_over_raft;
                if (m_config.reduce_crossing_wall)
                    m_avoid_crossing_perimeters.init_layer(*m_layer);

                if (this->config().gcode_label_objects) {
                    gcode += std::string("; printing object ") + instance_to_print.print_object.model_object()->name +
                             " id:" + std::to_string(instance_to_print.print_object.get_id()) + " copy " +
                             std::to_string(inst.id) + "\n";
                }
                // Ginger: per-object Parameter Sweep - switch the swept parameters to
                // this object's values before its extrusions are emitted.
                if (print.has_per_object_calib())
                    gcode += this->apply_per_object_sweep(print, instance_to_print.print_object);
                // exclude objects
                if (m_enable_exclude_object) {
                    const auto gflavor = print.config().gcode_flavor.value;
                    if (gflavor == gcfKlipper) {
                        m_writer.set_object_start_str(std::string("EXCLUDE_OBJECT_START NAME=") +
                                                      get_instance_name(&instance_to_print.print_object, inst.id) + "\n");
                    }
                    else if (gflavor == gcfMarlinLegacy || gflavor == gcfMarlinFirmware || gflavor == gcfRepRapFirmware) {
                        std::string str = std::string("M486 S") + std::to_string(inst.unique_id) + "\n";
                        m_writer.set_object_start_str(str);
                    }
                }

                // Orca(#7946): set current obj regardless of the `enable_overhang_speed` value, because
                // `enable_overhang_speed` is a PrintRegionConfig and here we don't have a region yet.
                // And no side effect doing this even if `enable_overhang_speed` is off, so don't bother
                // checking anything here.
                m_extrusion_quality_estimator.set_current_object(&instance_to_print.print_object);

                // When starting a new object, use the external motion planner for the first travel move.
                const Point &offset = instance_to_print.print_object.instances()[instance_to_print.instance_id].shift;
                std::pair<const PrintObject*, Point> this_object_copy(&instance_to_print.print_object, offset);
                if (m_last_obj_copy != this_object_copy)
                    m_avoid_crossing_perimeters.use_external_mp_once();
                m_last_obj_copy = this_object_copy;
                this->set_origin(unscale(offset));
                if (instance_to_print.object_by_extruder.support != nullptr) {
                    m_layer = layers[instance_to_print.layer_id].support_layer;
                    m_object_layer_over_raft = false;

                    //BBS: print supports' brims first
                    if (this->m_objSupportsWithBrim.find(instance_to_print.print_object.id()) != this->m_objSupportsWithBrim.end() && !print_wipe_extrusions) {
                        this->set_origin(0., 0.);
                        m_avoid_crossing_perimeters.use_external_mp();
                        for (const ExtrusionEntity* ee : print.m_supportBrimMap.at(instance_to_print.print_object.id()).entities) {
                            gcode += this->extrude_entity(*ee, "brim", m_config.support_speed.value);
                        }
                        m_avoid_crossing_perimeters.use_external_mp(false);
                        // Allow a straight travel move to the first object point.
                        m_avoid_crossing_perimeters.disable_once();
                        this->m_objSupportsWithBrim.erase(instance_to_print.print_object.id());
                    }
                    // When starting a new object, use the external motion planner for the first travel move.
                    const Point& offset = instance_to_print.print_object.instances()[instance_to_print.instance_id].shift;
                    std::pair<const PrintObject*, Point> this_object_copy(&instance_to_print.print_object, offset);
                    if (m_last_obj_copy != this_object_copy)
                        m_avoid_crossing_perimeters.use_external_mp_once();
                    m_last_obj_copy = this_object_copy;
                    this->set_origin(unscale(offset));
                    ExtrusionEntityCollection support_eec;

                    // BBS
                    WipingExtrusions& wiping_extrusions = const_cast<LayerTools&>(layer_tools).wiping_extrusions();
                    bool support_overridden = wiping_extrusions.is_support_overridden(layer_to_print.original_object);
                    bool support_intf_overridden = wiping_extrusions.is_support_interface_overridden(layer_to_print.original_object);

                    ExtrusionRole support_extrusion_role = instance_to_print.object_by_extruder.support_extrusion_role;
                    bool is_overridden = support_extrusion_role == erSupportMaterialInterface ? support_intf_overridden : support_overridden;
                    if (is_overridden == (print_wipe_extrusions != 0)) {
                        // Ginger (2026-09-27): parte di Seam position = Minimum travels (era continuous_path_mode).
                        if (m_config.seam_position.value == spMinimumTravels && ! print_wipe_extrusions) {
                            // Ginger: il support stampato PRIMA delle isole costava ogni layer il viaggio
                            // fine-oggetto -> support e poi support -> seam del wall. Rimandato: ogni
                            // entita' e' una tappa del giro delle isole (sotto); il resto a fine layer.
                            m_sp_support_coll = instance_to_print.object_by_extruder.support;
                            m_sp_support_role = support_extrusion_role;
                            m_sp_support_ents.clear();
                            for (const ExtrusionEntity *se : m_sp_support_coll->entities) {
                                const ExtrusionRole r = se->role();
                                if (r == support_extrusion_role || (support_extrusion_role == erMixed && r != erIroning))
                                    sp_append_entities_with_ends(se, m_sp_support_ents);
                            }
                            m_sp_support_done.assign(m_sp_support_ents.size(), 0);
                        } else {
                        gcode += this->extrude_support(
                            // support_extrusion_role is erSupportMaterial, erSupportTransition, erSupportMaterialInterface or erMixed for all extrusion paths.
                            *instance_to_print.object_by_extruder.support, support_extrusion_role);

                        // Make sure ironing is the last
                        if (support_extrusion_role == erMixed || support_extrusion_role == erSupportMaterialInterface) {
                            gcode += this->extrude_support(*instance_to_print.object_by_extruder.support, erIroning);
                        }
                        }
                    }

                    m_layer = layer_to_print.layer();
                    m_object_layer_over_raft = object_layer_over_raft;
                }
                // Sequential tool path ordering of multiple parts within the same object, aka. perimeter tracking (#5511)
                // Order the islands so the toolhead visits the nearest one next, instead of the fixed
                // construction order (which jumped back across the whole part on every layer). The tour
                // is seeded at the current nozzle position, so it also continues naturally across the
                // layer change. `island_repr` is each island's centroid; `island_order` the visit order.
                std::vector<ObjectByExtruder::Island> &islands = instance_to_print.object_by_extruder.islands;
                // Per-island candidate point cloud (downsampled extrusion points) for the travel tour,
                // so the order uses the real nearest approach to each island instead of a centroid.
                std::vector<std::vector<Point>> island_cand(islands.size());
                // An island can be EMPTY (a sliver whose walls and fill were all dropped): it still
                // sits in the list, but it prints nothing - its fallback candidate (last_pos) must
                // never become a look-ahead target, or the seam orientation optimizes toward a
                // phantom (measured: the phantom target fell exactly on the arrival point, tied the
                // anchor cost and flipped the infill entry to the far end - 252mm of travel).
                std::vector<char> island_real(islands.size(), 0);
                for (size_t i = 0; i < islands.size(); ++ i) {
                    Points pts;
                    for (const ObjectByExtruder::Island::Region &reg : islands[i].by_region)
                        for (const ExtrusionEntitiesPtr *lst : { &reg.perimeters, &reg.infills })
                            for (const ExtrusionEntity *ee : *lst)
                                ee->collect_points(pts);
                    island_real[i] = ! pts.empty();
                    // Cap to ~32 points per island by striding (keeps the tour cheap, still captures extent).
                    const size_t cap    = 32;
                    const size_t stride = pts.empty() ? 1 : std::max<size_t>(1, pts.size() / cap);
                    island_cand[i].reserve(cap + 1);
                    for (size_t k = 0; k < pts.size(); k += stride)
                        island_cand[i].emplace_back(pts[k]);
                    if (island_cand[i].empty())
                        island_cand[i].emplace_back(this->last_pos());
                }
                std::vector<Point>        island_entry;
                std::vector<Point>        next_layer_island_pts;
                // Ginger (2026-09-27): lo sguardo al layer sopra e' parte di Minimum travels (era continuous_path_mode).
                if (m_config.seam_position.value == spMinimumTravels && m_layer != nullptr && m_layer->upper_layer != nullptr) {
                    Points pts;
                    for (const LayerRegion *lr : m_layer->upper_layer->regions())
                        for (const ExtrusionEntity *e : lr->perimeters.entities)
                            e->collect_points(pts);
                    const size_t stride = pts.empty() ? 1 : std::max<size_t>(1, pts.size() / 256);
                    for (size_t k = 0; k < pts.size(); k += stride)
                        next_layer_island_pts.emplace_back(pts[k]);
                }
                // Ginger Minimum travels: ogni albero di support e' una TAPPA del giro delle isole, stampata intera
                // fra un'isola e l'altra (indici da n_islands in su). Stampato dal walk del muro sospendeva il muro a
                // meta' giro e ci tornava dopo tutti gli alberi; agganciato al router dell'infill dell'isola piu'
                // vicina, il router visitava tutti gli alberi del layer e tornava indietro a finire l'infill.
                // Al primo layer il support resta a fine layer: il brim dell'oggetto si stampa all'arrivo sulla
                // prima isola, e una tappa prima di quella metterebbe il support sul piano prima del brim.
                const size_t        n_islands = islands.size();
                std::vector<size_t> support_stop; // tappa extra -> indice in m_sp_support_ents
                if (m_sp_support_coll != nullptr && ! first_layer) {
                    for (size_t k = 0; k < m_sp_support_ents.size(); ++ k) {
                        Points pts;
                        m_sp_support_ents[k]->collect_points(pts);
                        if (pts.empty())
                            continue;
                        const size_t stride = std::max<size_t>(1, pts.size() / 32);
                        std::vector<Point> cand;
                        for (size_t q = 0; q < pts.size(); q += stride)
                            cand.emplace_back(pts[q]);
                        island_cand.emplace_back(std::move(cand));
                        island_real.emplace_back(1);
                        support_stop.emplace_back(k);
                    }
                }
                std::vector<size_t> island_order = order_islands_tour(island_cand, this->last_pos(), island_entry,
                                                                      next_layer_island_pts.empty() ? nullptr : &next_layer_island_pts);
                for (size_t island_seq = 0; island_seq < island_order.size(); ++ island_seq) {
                    // Con tappe di support il giro si RIPIANIFICA dalla posizione vera della testa a ogni tappa: il giro
                    // tratta un'isola come un punto (uscita = entrata), ma da un'isola grande si esce dall'altra parte, e un
                    // albero messo "subito dopo" poteva stare a centinaia di mm.
                    // Solo nei layer con tappe di support: gli altri restano col giro di sempre.
                    if (! support_stop.empty() && island_seq > 0 && island_order.size() - island_seq > 1) {
                        const std::vector<size_t> rest(island_order.begin() + island_seq, island_order.end());
                        std::vector<std::vector<Point>> sub;
                        sub.reserve(rest.size());
                        for (size_t r : rest)
                            sub.emplace_back(island_cand[r]);
                        std::vector<Point> sub_entry;
                        const std::vector<size_t> sub_order = order_islands_tour(sub, this->last_pos(), sub_entry,
                                                                                 next_layer_island_pts.empty() ? nullptr : &next_layer_island_pts);
                        for (size_t j = 0; j < sub_order.size(); ++ j)
                            island_order[island_seq + j] = rest[sub_order[j]];
                        for (size_t j = 0; j < rest.size(); ++ j)
                            island_entry[rest[j]] = sub_entry[j];
                    }
                    if (island_order[island_seq] >= n_islands) {
                        // tappa di support (un albero): stampato qui, fra un'isola e l'altra
                        const size_t k = support_stop[island_order[island_seq] - n_islands];
                        if (! m_sp_support_done[k]) {
                            m_sp_support_done[k] = 1;
                            if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                                std::fprintf(stderr, "[SPSUP] z=%.1f support: albero %zu come tappa %zu del giro\n",
                                             m_layer ? m_layer->print_z : -1., k, island_seq);
                            gcode += this->extrude_support_entities(ExtrusionEntitiesPtr{ const_cast<ExtrusionEntity *>(m_sp_support_ents[k]) }, nullptr);
                        }
                        continue;
                    }
                    ObjectByExtruder::Island &island = islands[island_order[island_seq]];
                    // Look-ahead target for seam orientation: the entry point of the NEXT REAL island
                    // in the tour (empty sliver islands print nothing and make no valid target).
                    const Point* next_island_target = nullptr;
                    for (size_t seq = island_seq + 1; seq < island_order.size(); ++ seq)
                        if (island_real[island_order[seq]]) {
                            next_island_target = &island_entry[island_order[seq]];
                            break;
                        }
                    const auto& by_region_specific = is_anything_overridden ? island.by_region_per_copy(by_region_per_copy_cache, static_cast<unsigned int>(instance_to_print.instance_id), extruder_id, print_wipe_extrusions != 0) : island.by_region;
                    //BBS: add brim by obj by extruder
                    if (first_layer) {
                        if (this->m_objsWithBrim.find(instance_to_print.print_object.id()) != this->m_objsWithBrim.end() && !print_wipe_extrusions) {
                            this->set_origin(0., 0.);
                            m_avoid_crossing_perimeters.use_external_mp();
                            for (const ExtrusionEntity* ee : print.m_brimMap.at(instance_to_print.print_object.id()).entities) {
                                gcode += this->extrude_entity(*ee, "brim", m_config.support_speed.value);
                            }
                            m_avoid_crossing_perimeters.use_external_mp(false);
                            // Allow a straight travel move to the first object point.
                            m_avoid_crossing_perimeters.disable_once();
                            this->m_objsWithBrim.erase(instance_to_print.print_object.id());
                        }
                    }
                    // When starting a new object, use the external motion planner for the first travel move.
                    const Point& offset = instance_to_print.print_object.instances()[instance_to_print.instance_id].shift;
                    std::pair<const PrintObject*, Point> this_object_copy(&instance_to_print.print_object, offset);
                    if (m_last_obj_copy != this_object_copy)
                        m_avoid_crossing_perimeters.use_external_mp_once();
                    m_last_obj_copy = this_object_copy;
                    this->set_origin(unscale(offset));
                    //FIXME the following code prints regions in the order they are defined, the path is not optimized in any way.

                    auto has_infill = [](const std::vector<ObjectByExtruder::Island::Region> &by_region) {
                        for (auto region : by_region) {
                            if (!region.infills.empty())
                                return true;
                        }
                        return false;
                    };
                    {
                        // Print perimeters of regions that has is_infill_first == false
                        gcode += this->extrude_perimeters(print, by_region_specific, first_layer, false, next_island_target);
                        if (!has_wipe_tower && need_insert_timelapse_gcode_for_traditional && !has_insert_timelapse_gcode && has_infill(by_region_specific)) {
                            gcode += this->retract(false, false, LiftType::NormalLift);

                            std::string timepals_gcode = insert_timelapse_gcode();
                            if(!timepals_gcode.empty()){
                            gcode += timepals_gcode;
                            m_writer.set_current_position_clear(false);
                            //BBS: check whether custom gcode changes the z position. Update if changed
                            double temp_z_after_timepals_gcode;
                            if (GCodeProcessor::get_last_z_from_gcode(timepals_gcode, temp_z_after_timepals_gcode)) {
                                Vec3d pos = m_writer.get_position();
                                pos(2) = temp_z_after_timepals_gcode;
                                m_writer.set_position(pos);
                            }
                            }
                            has_insert_timelapse_gcode = true;
                        }
                        // Then print infill
                        gcode += this->extrude_infill(print, by_region_specific, false);
                        // Then print perimeters of regions that has is_infill_first == true
                        gcode += this->extrude_perimeters(print, by_region_specific, first_layer, true, next_island_target);
                    }
                    // ironing
                    gcode += this->extrude_infill(print,by_region_specific, true);
                }
                // Ginger: support rimasto (primo layer, o fermata non stampata): a fine layer.
                if (m_sp_support_coll != nullptr) {
                    ExtrusionEntitiesPtr rest;
                    for (size_t k = 0; k < m_sp_support_ents.size(); ++ k)
                        if (! m_sp_support_done[k])
                            rest.push_back(const_cast<ExtrusionEntity *>(m_sp_support_ents[k]));
                    if (! rest.empty()) {
                        if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                            std::fprintf(stderr, "[SPSUP] z=%.1f support: %zu entita' restanti stampate a fine layer\n", m_layer ? m_layer->print_z : -1., rest.size());
                        gcode += this->extrude_support_entities(rest, nullptr);
                    }
                    if (m_sp_support_role == erMixed || m_sp_support_role == erSupportMaterialInterface)
                        gcode += this->extrude_support(*m_sp_support_coll, erIroning);
                    m_sp_support_coll   = nullptr;
                    m_sp_support_ents.clear();
                    m_sp_support_done.clear();
                }

                if (this->config().gcode_label_objects) {
                    gcode += std::string("; stop printing object ") +
                             instance_to_print.print_object.model_object()->name +
                             " id:" + std::to_string(instance_to_print.print_object.get_id()) + " copy " +
                             std::to_string(inst.id) + "\n";
                }
                // exclude objects
                // Don't set m_gcode_label_objects_end if you don't had to write the m_gcode_label_objects_start.
                if (!m_writer.is_object_start_str_empty()) {
                    m_writer.set_object_start_str("");
                } else if (m_enable_exclude_object) {
                    const auto gflavor = print.config().gcode_flavor.value;
                    if (gflavor == gcfKlipper) {
                        m_writer.set_object_end_str(std::string("EXCLUDE_OBJECT_END NAME=") +
                                                    get_instance_name(&instance_to_print.print_object, inst.id) + "\n");
                    } else if (gflavor == gcfMarlinLegacy || gflavor == gcfMarlinFirmware || gflavor == gcfRepRapFirmware) {
                        m_writer.set_object_end_str(std::string("M486 S-1\n"));
                    }
                }
            }
        }
    }
    if (first_layer) {
        for (auto iter = by_extruder.begin(); iter != by_extruder.end(); ++iter) {
            if (!iter->second.empty())
                m_initial_layer_extruders.insert(iter->first);
        }
    }

#if 0
    // Apply spiral vase post-processing if this layer contains suitable geometry
    // (we must feed all the G-code into the post-processor, including the first
    // bottom non-spiral layers otherwise it will mess with positions)
    // we apply spiral vase at this stage because it requires a full layer.
    // Just a reminder: A spiral vase mode is allowed for a single object per layer, single material print only.
    if (m_spiral_vase)
        gcode = m_spiral_vase->process_layer(std::move(gcode));

    // Apply cooling logic; this may alter speeds.
    if (m_cooling_buffer)
        gcode = m_cooling_buffer->process_layer(std::move(gcode), layer.id(),
            // Flush the cooling buffer at each object layer or possibly at the last layer, even if it contains just supports (This should not happen).
            object_layer || last_layer);

    file.write(gcode);
#endif

    BOOST_LOG_TRIVIAL(trace) << "Exported layer " << layer.id() << " print_z " << print_z <<
    log_memory_info();

    if (!has_wipe_tower && need_insert_timelapse_gcode_for_traditional && !has_insert_timelapse_gcode) {
        if (m_support_traditional_timelapse)
            m_support_traditional_timelapse = false;

        gcode += this->retract(false, false, LiftType::NormalLift);
        m_writer.add_object_change_labels(gcode);

        std::string timepals_gcode = insert_timelapse_gcode();
        if(!timepals_gcode.empty()){
        gcode += timepals_gcode;
        m_writer.set_current_position_clear(false);
        //BBS: check whether custom gcode changes the z position. Update if changed
        double temp_z_after_timepals_gcode;
        if (GCodeProcessor::get_last_z_from_gcode(timepals_gcode, temp_z_after_timepals_gcode)) {
            Vec3d pos = m_writer.get_position();
            pos(2) = temp_z_after_timepals_gcode;
            m_writer.set_position(pos);
        }
        }
    }

    result.gcode = std::move(gcode);
    result.cooling_buffer_flush = object_layer || raft_layer || last_layer;
    return result;
}

void GCode::apply_print_config(const PrintConfig &print_config)
{
    m_writer.apply_print_config(print_config);
    {
        // Ginger: hand the bed outline to the writer so it can refuse a spiral lift whose helix
        // would leave it. printable_area / bed_exclude_area live in plate coordinates, which is the
        // same space the writer emits once the plate offset is subtracted.
        auto to_polygon = [](const Pointfs &pts) {
            Polygon out;
            if (pts.size() >= 3) {
                out.points.reserve(pts.size());
                for (const Vec2d &pt : pts)
                    out.points.emplace_back(Point::new_scale(pt.x(), pt.y()));
            }
            return out;
        };
        Polygons excluded;
        if (Polygon area = to_polygon(print_config.bed_exclude_area.values); ! area.points.empty())
            excluded.emplace_back(std::move(area));
        m_writer.set_spiral_lift_area(to_polygon(print_config.printable_area.values), excluded);
    }
    m_config.apply(print_config);
    m_scaled_resolution = scaled<double>(print_config.resolution.value);
    m_enable_exclude_object = m_config.exclude_object;

#if ORCA_CHECK_GCODE_PLACEHOLDERS
    // If the gcode value is empty, set a value so that the check code within the parser is run
    for (auto opt : std::initializer_list<ConfigOptionString*>{
             &m_config.machine_start_gcode,
             &m_config.machine_end_gcode,
             &m_config.before_layer_change_gcode,
             &m_config.layer_change_gcode,
             &m_config.time_lapse_gcode,
             &m_config.change_filament_gcode,
             &m_config.change_extrusion_role_gcode,
             &m_config.printing_by_object_gcode,
             &m_config.machine_pause_gcode,
             &m_config.template_custom_gcode,
         }) {
        if (opt->empty())
            opt->set(new ConfigOptionString(";VALUE FOR TESTING"));
    }
    for (auto opt : std::initializer_list<ConfigOptionStrings*>{
             &m_config.filament_start_gcode,
             &m_config.filament_end_gcode
         }) {
        if (opt->empty())
            for (int i = 0; i < opt->size(); ++i)
                opt->set_at(new ConfigOptionString(";VALUE FOR TESTING"), i, 0);
    }
#endif
}

void GCode::append_full_config(const Print &print, std::string &str)
{
    const DynamicPrintConfig &cfg = print.full_print_config();
    // Sorted list of config keys, which shall not be stored into the G-code. Initializer list.
    static const std::set<std::string_view> banned_keys( {
        "compatible_printers"sv,
        "compatible_prints"sv,
        "print_host"sv,
        "print_host_webui"sv,
        "printhost_apikey"sv,
        "printhost_cafile"sv,
        "printhost_port"sv
    });
    auto is_banned = [](const std::string &key) {
        return banned_keys.find(key) != banned_keys.end();
    };
    std::ostringstream ss;
    for (const std::string& key : cfg.keys()) {
        if (!is_banned(key) && !cfg.option(key)->is_nil()) {
            if (key == "wipe_tower_x" || key == "wipe_tower_y") {
                ss << std::fixed << std::setprecision(3) << "; " << key << " = " << dynamic_cast<const ConfigOptionFloats*>(cfg.option(key))->get_at(print.get_plate_index()) << "\n";
            }
            if(key == "extruder_colour")
                ss << "; " << key << " = " << cfg.opt_serialize("filament_colour") << "\n";
            else
                ss << "; " << key << " = " << cfg.opt_serialize(key) << "\n";
        }
    }
    str += ss.str();
}

void GCode::set_extruders(const std::vector<unsigned int> &extruder_ids)
{
    m_writer.set_extruders(extruder_ids);

    // enable wipe path generation if any extruder has wipe enabled
    m_wipe.enable = false;
    for (auto id : extruder_ids)
        if (m_config.wipe.get_at(id)) {
            m_wipe.enable = true;
            break;
        }
}

void GCode::set_origin(const Vec2d &pointf)
{
    // if origin increases (goes towards right), last_pos decreases because it goes towards left
    const Point translate(
        scale_(m_origin(0) - pointf(0)),
        scale_(m_origin(1) - pointf(1))
    );
    m_last_pos += translate;
    m_wipe.path.translate(translate);
    m_origin = pointf;
}

std::string GCode::preamble()
{
    std::string gcode = m_writer.preamble();

    /*  Perform a *silent* move to z_offset: we need this to initialize the Z
        position of our writer object so that any initial lift taking place
        before the first layer change will raise the extruder from the correct
        initial Z instead of 0.  */
    m_writer.travel_to_z(m_config.z_offset.value);

    return gcode;
}

// called by GCode::process_layer()
std::string GCode::change_layer(coordf_t print_z)
{
    std::string gcode;
    if (m_layer_count > 0)
        // Increment a progress bar indicator.
        gcode += m_writer.update_progress(++ m_layer_index, m_layer_count);
    //BBS
    coordf_t z = print_z + m_config.z_offset.value;  // in unscaled coordinates
    if (EXTRUDER_CONFIG(retract_when_changing_layer) && m_writer.will_move_z(z)) {
        LiftType lift_type = this->to_lift_type(ZHopType(EXTRUDER_CONFIG(z_hop_types)));
        // Pellet screw law (Ginger): vertical lift only (a spiral / slope lift starts moving while the nozzle is still low)
        if (PelletScrewLaw::enabled(m_config))
            lift_type = LiftType::NormalLift;
        //BBS: force to use SpiralLift when change layer if lift type is auto
        else if (ZHopType(EXTRUDER_CONFIG(z_hop_types)) == ZHopType::zhtAuto)
            lift_type = LiftType::SpiralLift;
        gcode += this->retract(false, false, lift_type);
    }

    m_writer.add_object_change_labels(gcode);

    if (m_spiral_vase) {
        //BBS: force to normal lift immediately in spiral vase mode
        std::ostringstream comment;
        comment << "move to next layer (" << m_layer_index << ")";
        gcode += m_writer.travel_to_z(z, comment.str());
    }

    m_need_change_layer_lift_z = true;

    m_nominal_z = z;
    m_writer.get_position().z() = z;

    // forget last wiping path as wiping after raising Z is pointless
    // BBS. Dont forget wiping path to reduce stringing.
    //m_wipe.reset_path();

    return gcode;
}



static std::unique_ptr<EdgeGrid::Grid> calculate_layer_edge_grid(const Layer& layer)
{
    auto out = make_unique<EdgeGrid::Grid>();

    // Create the distance field for a layer below.
    const coord_t distance_field_resolution = coord_t(scale_(1.) + 0.5);
    out->create(layer.lslices, distance_field_resolution);
    out->calculate_sdf();
#if 0
        {
            static int iRun = 0;
            BoundingBox bbox = (*lower_layer_edge_grid)->bbox();
            bbox.min(0) -= scale_(5.f);
            bbox.min(1) -= scale_(5.f);
            bbox.max(0) += scale_(5.f);
            bbox.max(1) += scale_(5.f);
            EdgeGrid::save_png(*(*lower_layer_edge_grid), bbox, scale_(0.1f), debug_out_path("GCode_extrude_loop_edge_grid-%d.png", iRun++));
        }
#endif
    return out;
}

// Ginger single-path: true while the LAST wall of an island is emitted pinned to the infill
// entry. That seam is the wall->infill JUNCTION, not a free-standing scar: the scarf/seam-slope
// taper would park the wall end ~4mm short of it (measured 5.05mm constant wall->infill gap on
// the stool, scarf profile "all"), so the slope is suppressed for that one loop and the plain
// seam_gap clip applies. File-static on purpose: G-code generation is serial, and a GCode member
// would change the GCode.hpp layout (stale-obj ABI hazard on incremental MSBuild).
static bool s_single_path_hook_loop = false;

// Ginger (2026-09-07): tour dell'infill pianificato dal blocco seam (extrude_infill_routed in modo
// piano); l'emissione lo riusa tale e quale se parte entro pochi mm dall'inizio pianificato.
// Altrimenti ricostruiva il tour dalla posizione reale di fine muro (spostata dal seam gap) e
// trovava un tour diverso a pari costo che partiva con un salto di 88-153 mm invece di 0.
struct SinglePathPlannedTour { Point start; std::vector<std::pair<const ExtrusionEntity *, bool>> stops; bool valid = false; double cost = 0.; };
static SinglePathPlannedTour s_single_path_planned_tour;

// Ginger (il "buco dei muri"): unita' di riempimento che stampa la CAMMINATA
// DEL MURO, sospendendosi al vertice piu' vicino, invece del router dopo. Con piu' muri il
// riempimento si spezza in due aree lontane (misurato: 3 muri sullo stool, un salto di 163 mm per
// layer, uno per layer, su 277 layer) mentre il muro passa accanto a tutte e due, a 3 mm. Il muro
// e' l'unico ponte disponibile, ma va speso PRIMA: quando tocca al riempimento, di muro non ne
// resta. Qui le fermate del tour pianificato che convengono si tolgono al router e diventano
// contatti del walk. Lista svuotata prima di ogni piano.
static std::vector<const ExtrusionEntity *> s_sp_infill_walked; // candidate scelte dal piano
static std::vector<const ExtrusionEntity *> s_sp_infill_done;   // stampate davvero dal walk

std::string GCode::extrude_loop(ExtrusionLoop loop, std::string description, double speed, const ExtrusionEntitiesPtr& region_perimeters, const Point* start_point)
{
    
    // get a copy; don't modify the orientation of the original loop object otherwise
    // next copies (if any) would not detect the correct orientation

    bool is_hole = (loop.loop_role() & elrHole) == elrHole;

    if (m_config.spiral_mode && !is_hole) {
        // if spiral vase, we have to ensure that all contour are in the same orientation.
        loop.make_counter_clockwise();
    }
    //if (loop.loop_role() == elrSkirt && (this->m_layer->id() % 2 == 1))
    //    loop.reverse();

    // find the point of the loop that is closest to the current extruder position
    // or randomize if requested;
    // or, if `start_point` is specified, start the loop at point closest to it
    Point last_pos = start_point ? *start_point : this->last_pos();
    float seam_overhang = std::numeric_limits<float>::lowest();
    if (!m_config.spiral_mode && description == "perimeter") {
        assert(m_layer != nullptr);
        // Ginger: il punto imposto dal piano di Minimum travels (fine muro = inizio riempimento, travel
        // zero) NON apre piu' il loop qui scavalcando il SeamPlacer: si passa a place_seam, che lo
        // riconosce come politica "minimum travels" (seam_position). La decisione resta di chi
        // possiede il percorso, ma e' visibile da dentro il SeamPlacer invece che aggirarlo.
        m_seam_placer.place_seam(m_layer, loop, last_pos, seam_overhang, start_point);
    } else
        loop.split_at(last_pos, false);

    const auto seam_scarf_type = m_config.seam_slope_type.value;
    // Ginger: la seam viene dalla politica di travel quando e' stata appuntata a una giunzione
    // (s_single_path_hook_loop) OPPURE quando l'utente ha scelto "minimum travels" da solo. In
    // entrambi i casi lo scarf va soppresso, per due ragioni diverse: appuntata, la sua rampa
    // finirebbe il muro prima della giunzione e rimetterebbe il travel; scelta da sola,
    // place_seam esce senza consultare il proprio modello e quindi senza calcolare `overhang`,
    // che resta a lowest() - il test su scarf_overhang_threshold passerebbe SEMPRE e lo scarf
    // finirebbe anche sulle seam a sbalzo, dove chi l'ha acceso non lo vuole.
    const bool seam_from_travel_policy = s_single_path_hook_loop ||
        (m_layer != nullptr && m_layer->object()->config().seam_position.value == spMinimumTravels);
    bool enable_seam_slope = ((seam_scarf_type == SeamScarfType::External && !is_hole) || seam_scarf_type == SeamScarfType::All) &&
        ! seam_from_travel_policy &&
        ! PelletScrewLaw::enabled(m_config) &&   // Ginger: the law owns the seam (takeover; also object / part overrides)
        !m_config.spiral_mode &&
        (loop.role() == erExternalPerimeter || (loop.role() == erPerimeter && m_config.seam_slope_inner_walls)) &&
        layer_id() > 0;
    const auto nozzle_diameter = EXTRUDER_CONFIG(nozzle_diameter);
    if (enable_seam_slope && m_config.seam_slope_conditional.value) {
        enable_seam_slope = loop.is_smooth(m_config.scarf_angle_threshold.value * M_PI / 180., nozzle_diameter);
    }

    if (enable_seam_slope && m_config.seam_slope_conditional.value && m_config.scarf_overhang_threshold.value > 0.0f) {
        const auto _line_width = loop.role() == erExternalPerimeter ? m_config.outer_wall_line_width.get_abs_value(nozzle_diameter) :
                                                                      m_config.inner_wall_line_width.get_abs_value(nozzle_diameter);
        enable_seam_slope      = seam_overhang < m_config.scarf_overhang_threshold.value * 0.01f * _line_width;
    }

    // clip the path to avoid the extruder to get exactly on the first point of the loop;
    // if polyline was shorter than the clipping distance we'd get a null polyline, so
    // we discard it in that case
    const double seam_gap = scale_(m_config.seam_gap.get_abs_value(nozzle_diameter));
    const double clip_length = m_enable_loop_clipping && !enable_seam_slope ? seam_gap : 0;

    // get paths
    ExtrusionPaths paths;
    loop.clip_end(clip_length, &paths);
    if (paths.empty()) return "";

    // SoftFever: check loop lenght for small perimeter. 
    double small_peri_speed = -1;
    if (speed == -1 && loop.length() <= SMALL_PERIMETER_LENGTH(m_config.small_perimeter_threshold.value)) {
        if(m_config.small_perimeter_speed == 0)
            small_peri_speed = m_config.outer_wall_speed * 0.5;
        else
            small_peri_speed = m_config.small_perimeter_speed.get_abs_value(m_config.outer_wall_speed);
    }

    // extrude along the path
    std::string gcode;
    
    // Orca:
    // Port of "wipe inside before extruding an external perimeter" feature from super slicer
    // If region perimeters size not greater than or equal to 2, then skip the wipe inside move as we will extrude in mid air
    // as no neighbouring perimeter exists. If an internal perimeter exists, we should find 2 perimeters touching the de-retraction point
    // 1 - the currently printed external perimeter and 2 - the neighbouring internal perimeter.
    if (m_config.wipe_before_external_loop.value && !PelletScrewLaw::enabled(m_config) && !paths.empty() && paths.front().size() > 1 && paths.back().size() > 1 && paths.front().role() == erExternalPerimeter && region_perimeters.size() > 1) {
        const bool is_full_loop_ccw = loop.polygon().is_counter_clockwise();
        bool is_hole_loop = (loop.loop_role() & ExtrusionLoopRole::elrHole) != 0; // loop.make_counter_clockwise();
        const double nozzle_diam = nozzle_diameter;

        // note: previous & next are inverted to extrude "in the opposite direction, and we are "rewinding"
        Point previous_point = paths.front().polyline.points[1];
        Point current_point = paths.front().polyline.points.front();
        Point next_point = paths.back().polyline.points.back();

        // can happen if seam_gap is null
        if (next_point == current_point) {
            next_point = paths.back().polyline.points[paths.back().polyline.points.size() - 2];
        }

        Point a = next_point;  // second point
        Point b = previous_point;  // second to last point
        if ((is_hole_loop ? !is_full_loop_ccw : is_full_loop_ccw)) {
            // swap points
            std::swap(a, b);
        }

        double angle = current_point.ccw_angle(a, b) / 3;

        // turn outwards if contour, turn inwwards if hole
        if (is_hole_loop ? !is_full_loop_ccw : is_full_loop_ccw) angle *= -1;

        Vec2d current_pos = current_point.cast<double>();
        Vec2d next_pos = next_point.cast<double>();
        Vec2d vec_dist = next_pos - current_pos;
        double vec_norm = vec_dist.norm();
        // Offset distance is the minimum between half the nozzle diameter or half the line width for the upcomming perimeter
        // This is to mimimize potential instances where the de-retraction is performed on top of a neighbouring
        // thin perimeter due to arachne reducing line width.
        coordf_t dist = std::min(scaled(nozzle_diam) * 0.5, scaled(paths.front().width) * 0.5);

        // FIXME Hiding the seams will not work nicely for very densely discretized contours!
        Point pt = (current_pos + vec_dist * (2 * dist / vec_norm)).cast<coord_t>();
        pt.rotate(angle, current_point);
        pt = (current_pos + vec_dist * (2 * dist / vec_norm)).cast<coord_t>();
        pt.rotate(angle, current_point);
        
        // Search region perimeters for lines that are touching the de-retraction point.
        // If an internal perimeter exists, we should find 2 perimeters touching the de-retraction point
        // 1: the currently printed external perimeter and 2: the neighbouring internal perimeter.
        int discoveredTouchingLines = 0;
        for (const ExtrusionEntity* ee : region_perimeters){
            auto potential_touching_line = ee->as_polyline();
            AABBTreeLines::LinesDistancer<Line> potential_touching_line_distancer{potential_touching_line.lines()};
            auto touching_line = potential_touching_line_distancer.all_lines_in_radius(pt, scale_(nozzle_diam));
            if(touching_line.size()){
                discoveredTouchingLines ++;
                if(discoveredTouchingLines > 1) break; // found 2 touching lines. End the search early.
            }
        }
        // found 2 perimeters touching the de-retraction point. Its safe to deretract as the point will be
        // inside the model
        if(discoveredTouchingLines > 1){
            // use extrude instead of travel_to_xy to trigger the unretract
            ExtrusionPath fake_path_wipe(Polyline{pt, current_point}, paths.front());
            fake_path_wipe.set_force_no_extrusion(true);
            fake_path_wipe.mm3_per_mm = 0;
            //fake_path_wipe.set_extrusion_role(erExternalPerimeter);
            gcode += extrude_path(fake_path_wipe, "move inwards before retraction/seam", speed);
        }
    }


    const auto speed_for_path = [&speed, &small_peri_speed](const ExtrusionPath& path) {
        // don't apply small perimeter setting for overhangs/bridges/non-perimeters
        const bool is_small_peri = is_perimeter(path.role()) && !is_bridge(path.role()) && small_peri_speed > 0;
        return is_small_peri ? small_peri_speed : speed;
    };

    
    //Orca: Adaptive PA: calculate average mm3_per_mm value over the length of the loop.
    //This is used for adaptive PA
    m_multi_flow_segment_path_pa_set = false; // always emit PA on the first path of the loop
    m_multi_flow_segment_path_average_mm3_per_mm = 0;
    double weighted_sum_mm3_per_mm = 0.0;
    double total_multipath_length = 0.0;
    for (const ExtrusionPath& path : paths) {
        if(!path.is_force_no_extrusion()){
            double path_length = unscale<double>(path.length()); //path length in mm
            weighted_sum_mm3_per_mm += path.mm3_per_mm * path_length;
            total_multipath_length += path_length;
        }
    }
    if (total_multipath_length > 0.0)
        m_multi_flow_segment_path_average_mm3_per_mm = weighted_sum_mm3_per_mm / total_multipath_length;
    // Orca: end of multipath average mm3_per_mm value calculation

    // Ginger: closed loop for the pellet screw law stop exit (strappo, PelletScrewLaw::plan_strappo): the material is on
    // the left of the print direction for a CCW contour or a CW hole, on the right otherwise.
    if (PelletScrewLaw::enabled(m_config))
        gcode += std::string(";_ERS_PATH loop=1 side=") + (is_hole == loop.is_counter_clockwise() ? "R" : "L") + "\n";

    if (!enable_seam_slope) {
        for (ExtrusionPaths::iterator path = paths.begin(); path != paths.end(); ++path) {
            gcode += this->_extrude(*path, description, speed_for_path(*path));
            // Orca: Adaptive PA - dont adapt PA after the first pultipath extrusion is completed
            // as we have already set the PA value to the average flow over the totality of the path
            // in the first extrude move
            // TODO: testing is needed with slope seams and adaptive PA.
            m_multi_flow_segment_path_pa_set = true;
        }
    } else {
        // Create seam slope
        double start_slope_ratio;
        if (m_config.seam_slope_start_height.percent) {
            start_slope_ratio = m_config.seam_slope_start_height.value / 100.;
        } else {
            // Get the ratio against current layer height
            double h = paths.front().height;
            start_slope_ratio = m_config.seam_slope_start_height.value / h;
        }
        if (start_slope_ratio >= 1)
            start_slope_ratio = 0.99;

        double loop_length = 0.;
        for (const auto & path : paths) {
            loop_length += unscale_(path.length());
        }

        const bool   slope_entire_loop        = m_config.seam_slope_entire_loop;
        const double slope_min_length         = slope_entire_loop ? loop_length : std::min(m_config.seam_slope_min_length.value, loop_length);
        const int    slope_steps              = m_config.seam_slope_steps;
        const double slope_max_segment_length = scale_(slope_min_length / slope_steps);

        // Calculate the sloped loop
        ExtrusionLoopSloped new_loop(paths, seam_gap, slope_min_length, slope_max_segment_length, start_slope_ratio, loop.loop_role());
        new_loop.clip_slope(seam_gap);

        // Then extrude it
        for (const auto& p : new_loop.get_all_paths()) {
            gcode += this->_extrude(*p, description, speed_for_path(*p));
            // Orca: Adaptive PA - dont adapt PA after the first pultipath extrusion is completed
            // as we have already set the PA value to the average flow over the totality of the path
            // in the first extrude move
            m_multi_flow_segment_path_pa_set = true;
        }

        // Fix path for wipe
        if (!new_loop.ends.empty()) {
            paths.clear();
            // The start slope part is ignored as it overlaps with the end part
            paths.reserve(new_loop.paths.size() + new_loop.ends.size());
            paths.insert(paths.end(), new_loop.paths.begin(), new_loop.paths.end());
            paths.insert(paths.end(), new_loop.ends.begin(), new_loop.ends.end());
        }
    }

    // BBS
    if (m_wipe.enable) {
        m_wipe.path = Polyline();
        for (ExtrusionPath &path : paths) {
            //BBS: Don't need to save duplicated point into wipe path
            if (!m_wipe.path.empty() && !path.empty() &&
                m_wipe.path.last_point() == path.first_point())
                m_wipe.path.append(path.polyline.points.begin() + 1, path.polyline.points.end());
            else
                m_wipe.path.append(path.polyline);  // TODO: don't limit wipe to last path
        }
    }

    // make a little move inwards before leaving loop
    if (m_config.wipe_on_loops.value && !PelletScrewLaw::enabled(m_config) && paths.back().role() == erExternalPerimeter && m_layer != NULL && m_config.wall_loops.value > 1 && paths.front().size() >= 2 && paths.back().polyline.points.size() >= 3) {
        // detect angle between last and first segment
        // the side depends on the original winding order of the polygon (inwards for contours, outwards for holes)
        //FIXME improve the algorithm in case the loop is tiny.
        //FIXME improve the algorithm in case the loop is split into segments with a low number of points (see the Point b query).
        Point a = paths.front().polyline.points[1];  // second point
        Point b = *(paths.back().polyline.points.end()-3);       // second to last point
        if (is_hole == loop.is_counter_clockwise()) {
            // swap points
            Point c = a; a = b; b = c;
        }

        double angle = paths.front().first_point().ccw_angle(a, b) / 3;

        // turn inwards if contour, turn outwards if hole
        if (is_hole == loop.is_counter_clockwise()) angle *= -1;

        // create the destination point along the first segment and rotate it
        // we make sure we don't exceed the segment length because we don't know
        // the rotation of the second segment so we might cross the object boundary
        Vec2d  p1 = paths.front().polyline.points.front().cast<double>();
        Vec2d  p2 = paths.front().polyline.points[1].cast<double>();
        Vec2d  v  = p2 - p1;
        double nd = scale_(EXTRUDER_CONFIG(nozzle_diameter));
        double l2 = v.squaredNorm();
        // Shift by no more than a nozzle diameter.
        //FIXME Hiding the seams will not work nicely for very densely discretized contours!
        //BBS. shorten the travel distant before the wipe path
        double threshold = 0.2;
        Point  pt = (p1 + v * threshold).cast<coord_t>();
        if (nd * nd < l2)
            pt = (p1 + threshold * v * (nd / sqrt(l2))).cast<coord_t>();
        //Point pt = ((nd * nd >= l2) ? (p1+v*0.4): (p1 + 0.2 * v * (nd / sqrt(l2)))).cast<coord_t>();
        pt.rotate(angle, paths.front().polyline.points.front());
        // generate the travel move
        gcode += m_writer.extrude_to_xy(this->point_to_gcode(pt), 0,"move inwards before travel",true);
    }

    return gcode;
}

std::string GCode::extrude_multi_path(ExtrusionMultiPath multipath, std::string description, double speed)
{
    // extrude along the path
    std::string gcode;
    
    //Orca: calculate multipath average mm3_per_mm value over the length of the path.
    //This is used for adaptive PA
    m_multi_flow_segment_path_pa_set = false; // always emit PA on the first path of the multi-path
    m_multi_flow_segment_path_average_mm3_per_mm = 0;
    double weighted_sum_mm3_per_mm = 0.0;
    double total_multipath_length = 0.0;
    for (const ExtrusionPath& path : multipath.paths) {
        if(!path.is_force_no_extrusion()){
            double path_length = unscale<double>(path.length()); //path length in mm
            weighted_sum_mm3_per_mm += path.mm3_per_mm * path_length;
            total_multipath_length += path_length;
        }
    }
    if (total_multipath_length > 0.0)
        m_multi_flow_segment_path_average_mm3_per_mm = weighted_sum_mm3_per_mm / total_multipath_length;
    // Orca: end of multipath average mm3_per_mm value calculation
    
    for (ExtrusionPath path : multipath.paths){
        gcode += this->_extrude(path, description, speed);
        // Orca: Adaptive PA - dont adapt PA after the first pultipath extrusion is completed
        // as we have already set the PA value to the average flow over the totality of the path
        // in the first extrude move.
        m_multi_flow_segment_path_pa_set = true;
    }

    // BBS
    if (m_wipe.enable) {
        m_wipe.path = Polyline();
        for (ExtrusionPath &path : multipath.paths) {
            //BBS: Don't need to save duplicated point into wipe path
            if (!m_wipe.path.empty() && !path.empty() &&
                m_wipe.path.last_point() == path.first_point())
                m_wipe.path.append(path.polyline.points.begin() + 1, path.polyline.points.end());
            else
                m_wipe.path.append(path.polyline); // TODO: don't limit wipe to last path
        }
        m_wipe.path.reverse();
    }

    return gcode;
}

std::string GCode::extrude_entity(const ExtrusionEntity &entity, std::string description, double speed, const ExtrusionEntitiesPtr& region_perimeters, const Point* start_point)
{
    if (const ExtrusionPath* path = dynamic_cast<const ExtrusionPath*>(&entity))
        return this->extrude_path(*path, description, speed);
    else if (const ExtrusionMultiPath* multipath = dynamic_cast<const ExtrusionMultiPath*>(&entity))
        return this->extrude_multi_path(*multipath, description, speed);
    else if (const ExtrusionLoop* loop = dynamic_cast<const ExtrusionLoop*>(&entity))
        return this->extrude_loop(*loop, description, speed, region_perimeters, start_point);
    else
        throw Slic3r::InvalidArgument("Invalid argument supplied to extrude()");
    return "";
}

std::string GCode::extrude_path(ExtrusionPath path, std::string description, double speed)
{
    // Orca: Reset average multipath flow as this is a single line, single extrude volumetric speed path
    m_multi_flow_segment_path_pa_set = false;
    m_multi_flow_segment_path_average_mm3_per_mm = 0;
    //    description += ExtrusionEntity::role_to_string(path.role());
    std::string gcode = this->_extrude(path, description, speed);
    if (m_wipe.enable) {
        m_wipe.path = std::move(path.polyline);
        m_wipe.path.reverse();
    }

    return gcode;
}

// Ginger single-path infill: the connected sparse-infill path/loop has its ends ON the inner wall
// (they are projected onto the boundary). An open path may only be entered at an end point and exits
// at the other end (so choosing the entry also chooses the print direction); a closed loop is entered
// and exited at the same seam point; the travel cost of a candidate is |entry - from| plus, with a
// look-ahead target `to` (= where the toolhead heads after this island), |exit - to|.
// infill_connection_anchor() returns the cheapest ENTRY (to pin the wall seam on it -> zero
// wall->infill travel); infill_connection_min_cost() returns just the cost, to price a prospective
// wall seam position (rib anchor choice) without committing to it.
//
// Enumerate every permissible (entry, exit) connection pair of the region's infill and feed it to
// `consider`. Roles whose infill can be hooked: sparse (erInternalInfill, connected into one
// path/loop) plus the solid surfaces (internal solid, top, bottom). Bridges and ironing are excluded
// (special flow / finishing pass).
// Roles whose infill may be hooked to a wall seam: sparse plus the solid surfaces. Bridges and
// ironing are excluded (special flow / finishing pass) - pinning the seam onto one of those puts
// the wall's start on a pass the infill router will not begin at.
static bool sp_role_connectable(ExtrusionRole r)
{
    return r == erInternalInfill || r == erSolidInfill || r == erTopSolidInfill || r == erBottomSurface;
}

static void for_each_infill_connection_candidate(const ExtrusionEntitiesPtr &infills, const std::function<void(const Point &entry, const Point &exit)> &consider)
{
    auto is_connectable = [](ExtrusionRole r) { return sp_role_connectable(r); };
    std::function<void(const ExtrusionEntity*)> visit = [&](const ExtrusionEntity *ee) {
        if (const auto *eec = dynamic_cast<const ExtrusionEntityCollection*>(ee)) {
            // A no_sort collection of a connectable role (monotonic solid/top/bottom) is ONE ordered
            // path printed in stored order - treat it as a unit. Its only valid entry is the sequence
            // start (the chainer keeps no_sort order, so the wall seam must land there); the exit is the
            // sequence end. Do NOT recurse into the leaves, or the anchor could grab a mid-sequence line
            // end and the chainer would still begin at first_point -> a real wall->infill travel.
            if (eec->no_sort && ! eec->entities.empty() && is_connectable(eec->entities.front()->role())) {
                if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                    std::fprintf(stderr, "[SPHOOK] no_sort unit n=%zu first=(%.1f,%.1f) last=(%.1f,%.1f)\n",
                                 eec->entities.size(),
                                 eec->first_point().x() * SCALING_FACTOR, eec->first_point().y() * SCALING_FACTOR,
                                 eec->last_point().x() * SCALING_FACTOR, eec->last_point().y() * SCALING_FACTOR);
                consider(eec->first_point(), eec->last_point());
                return;
            }
            for (const ExtrusionEntity *c : eec->entities)
                visit(c);
            return;
        }
        if (! is_connectable(ee->role()))
            return;
        if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(ee)) {
            // Closed loop (connected sparse single path): entry == exit == the chosen seam point.
            Points pts;
            loop->collect_points(pts);
            for (const Point &p : pts)
                consider(p, p);
        } else {
            // Open path: enter at one end, exit at the other (both print directions considered).
            consider(ee->first_point(), ee->last_point());
            consider(ee->last_point(),  ee->first_point());
        }
    };
    for (const ExtrusionEntity *ee : infills)
        visit(ee);
}

// Ginger: la catena fra layer va chiusa IN AVANTI -
// l'EXIT dell'infill di questo layer deve cadere dove il layer successivo vorra' la seam del
// wall (cioe' vicino a un entry del suo infill, gia' calcolato). `next_pts` = candidati entry
// del layer sopra; il costo di ogni (entry,exit) include la distanza exit -> piu' vicino.
static double dist_to_nearest(const Point &p, const Points &pts)
{
    double best = 0.;
    if (pts.empty())
        return best;
    best = std::numeric_limits<double>::max();
    for (const Point &q : pts)
        best = std::min(best, (q - p).cast<double>().norm());
    return best;
}

static bool infill_connection_anchor(const ExtrusionEntitiesPtr &infills, const Point &from, const Point *to, Point &out, const Points *next_pts = nullptr)
{
    // Ginger (layer 1): con DUE path aperti nell'isola
    // il verso del primo decide il travel verso il secondo - il costo deve includere il salto
    // exit->entry successivo, e la seam del muro va sullo start del verso scelto. Caso esatto
    // a 2 unita' aperte: enumerazione completa (2 versi x 2 ordini).
    {
        struct OpenUnit { Point a, b; };
        std::vector<OpenUnit> units;
        bool only_open = true;
        std::function<void(const ExtrusionEntity*)> scan = [&](const ExtrusionEntity *ee) {
            if (const auto *eec = dynamic_cast<const ExtrusionEntityCollection*>(ee)) {
                if (eec->no_sort) { only_open = false; return; }
                for (const ExtrusionEntity *c : eec->entities) scan(c);
                return;
            }
            if (dynamic_cast<const ExtrusionLoop*>(ee) != nullptr) { only_open = false; return; }
            // Ginger (2026-08-29, code review): stesso filtro di ruolo del percorso generale.
            // Senza, una regione con un path sparse aperto piu' un bridge (o l'ironing, o un
            // gap fill) cadeva in questo ramo e la seam del muro finiva puntata sulla passata
            // di finitura - che il router dell'infill non usa come partenza.
            if (! sp_role_connectable(ee->role()))
                return;
            units.push_back({ ee->first_point(), ee->last_point() });
        };
        for (const ExtrusionEntity *ee : infills) scan(ee);
        if (only_open && units.size() == 2) {
            // Lessicografico: prima il SALTO fra le due unita' (interrompe l'estrusione in
            // mezzo al pezzo: transizione ERS + ripartenza), poi arrivo+uscita. Sul layer 1
            // dello stool: il minimo-somma teneva 378mm in mezzo; cosi' il salto scende a
            // ~18mm e il residuo si sposta all'arrivo, dove il flusso e' gia' interrotto.
            double best_hop = std::numeric_limits<double>::max();
            double best_rest = std::numeric_limits<double>::max();
            Point  pick;
            for (int first = 0; first < 2; ++ first)
                for (int d1 = 0; d1 < 2; ++ d1)
                    for (int d2 = 0; d2 < 2; ++ d2) {
                        const OpenUnit &u1 = units[first];
                        const OpenUnit &u2 = units[1 - first];
                        const Point &e1 = d1 ? u1.b : u1.a, &x1 = d1 ? u1.a : u1.b;
                        const Point &e2 = d2 ? u2.b : u2.a, &x2 = d2 ? u2.a : u2.b;
                        const double hop  = (e2 - x1).cast<double>().norm();
                        double       rest = (e1 - from).cast<double>().norm();
                        if (to)
                            rest += (*to - x2).cast<double>().norm();
                        if (next_pts)
                            rest += dist_to_nearest(x2, *next_pts);
                        if (hop < best_hop - scale_(0.5) ||
                            (hop < best_hop + scale_(0.5) && rest < best_rest)) {
                            best_hop = std::min(best_hop, hop); best_rest = rest; pick = e1;
                        }
                    }
            if (best_hop < std::numeric_limits<double>::max()) {
                out = pick;
                return true;
            }
        }
    }
    bool   found     = false;
    double best_cost = std::numeric_limits<double>::max();
    double best_near = std::numeric_limits<double>::max();
    // Tie-break on the IMMEDIATE leg: by the triangle inequality the look-ahead term can never
    // make the far entry strictly cheaper (|far-t| - |near-t| <= |far-near|), so a tie means the
    // total is the same either way - and then the near entry is the one that does not spend the
    // whole mouth as an up-front travel. Measured (stool L258, phantom empty island whose target
    // fell exactly on the arrival point): the exact tie picked the far end, 252mm of travel.
    const double tie_eps = scale_(0.5);
    for_each_infill_connection_candidate(infills, [&](const Point &entry, const Point &exit) {
        double d_near = (entry - from).cast<double>().norm();
        double cost = d_near;
        if (to)
            cost += (exit - *to).cast<double>().norm();
        if (next_pts)
            cost += dist_to_nearest(exit, *next_pts);
        if (cost < best_cost - tie_eps || (cost <= best_cost + tie_eps && d_near < best_near)) {
            best_cost = std::min(best_cost, cost); best_near = d_near; out = entry; found = true;
        }
    });
    return found;
}

// Cheapest infill hook when the wall exits at `from`: min over the candidates of |entry - from|
// (+ |exit - to| with a look-ahead target). Used to PRICE a seam position without committing to it.
static bool infill_connection_min_cost(const ExtrusionEntitiesPtr &infills, const Point &from, const Point *to, double &cost_out)
{
    bool found = false;
    cost_out   = std::numeric_limits<double>::max();
    for_each_infill_connection_candidate(infills, [&](const Point &entry, const Point &exit) {
        double cost = (entry - from).cast<double>().norm();
        if (to)
            cost += (exit - *to).cast<double>().norm();
        if (cost < cost_out) { cost_out = cost; found = true; }
    });
    return found;
}

// Ginger surface_start_at_wall: a concentric or spiral surface stored outside-in by FillBase
// (order_surface_outside_in). It must be entered at its first entity, next to the outline: from the
// other end it would start at the centre of the island. `spiral_only` keeps only Archimedean chords, whose
// entry (the outer end of the spiral) is fixed by the geometry.
static bool is_surface_from_wall(const ExtrusionEntityCollection &eec, const PrintRegionConfig &region_config, bool spiral_only)
{
    if (! region_config.surface_start_at_wall || ! eec.no_sort || eec.entities.empty())
        return false;
    auto ordered = [spiral_only](InfillPattern p) {
        return p == ipArchimedeanChords || (! spiral_only && p == ipConcentric);
    };
    // The chain may start with gap fill, also inside a linked run (connect top / bottom surface): the
    // surface role is the first other one.
    ExtrusionRole role = erNone;
    for (const ExtrusionEntity *ee : eec.entities) {
        if (const auto *mp = dynamic_cast<const ExtrusionMultiPath *>(ee)) {
            for (const ExtrusionPath &p : mp->paths)
                if (p.role() != erGapFill) { role = p.role(); break; }
        } else if (ee->role() != erGapFill)
            role = ee->role();
        if (role != erNone)
            break;
    }
    return (role == erBottomSurface  && ordered(region_config.bottom_surface_pattern.value)) ||
           (role == erTopSolidInfill && ordered(region_config.top_surface_pattern.value)) ||
           (role == erSolidInfill    && ordered(region_config.internal_solid_infill_pattern.value));
}

static bool is_spiral_surface(const ExtrusionEntityCollection &eec, const PrintRegionConfig &region_config)
{
    return ! eec.entities.empty() && dynamic_cast<const ExtrusionLoop *>(eec.entities.front()) == nullptr &&
           is_surface_from_wall(eec, region_config, true);
}

// Turning a spiral surface about the centre of its island moves its entry to any point of the rim, so the
// spiral can start where the wall ended without moving the seam. The turned fill covers the same area only
// where the area is invariant under the turn (a disc, a ring): checked by turning sample points of the fill
// and requiring each to land within 3/4 of a line width of an original path or wall. The walls are part of
// the reference because without gap fill the last spiral turn leaves a crescent up to one line wide
// against them; they also give the centre, which the extent of the spiral alone misses by up to half a
// line.
class SpiralTurn {
public:
    SpiralTurn(const ExtrusionEntityCollection &eec, const ExtrusionEntitiesPtr &walls)
    {
        Lines  lines;
        Points all;
        Points wall_pts;
        bool   arcs = false;
        for (const ExtrusionEntity *w : walls) {
            Points pts;
            w->collect_points(pts);
            for (size_t i = 1; i < pts.size(); ++ i)
                if (pts[i - 1] != pts[i])
                    lines.emplace_back(pts[i - 1], pts[i]);
            if (dynamic_cast<const ExtrusionLoop *>(w) != nullptr && pts.size() > 2 && pts.front() != pts.back())
                lines.emplace_back(pts.back(), pts.front()); // close the loop
            append(wall_pts, std::move(pts));
        }
        auto take_path = [this, &arcs](const ExtrusionPath &path) {
            arcs |= ! path.polyline.fitting_result.empty();
            if (m_tol == 0. && path.role() != erGapFill)
                m_tol = 0.75 * scale_(double(path.width));
        };
        for (const ExtrusionEntity *ee : eec.entities) {
            if (const auto *path = dynamic_cast<const ExtrusionPath *>(ee))
                take_path(*path);
            else if (const auto *mp = dynamic_cast<const ExtrusionMultiPath *>(ee))
                for (const ExtrusionPath &p : mp->paths)
                    take_path(p);
            else
                arcs = true; // nothing else is expected in a spiral surface: leave it alone
            Points pts;
            ee->collect_points(pts);
            for (size_t i = 1; i < pts.size(); ++ i)
                if (pts[i - 1] != pts[i]) // a linked run repeats the joint point
                    lines.emplace_back(pts[i - 1], pts[i]);
            append(all, std::move(pts));
        }
        if (arcs || all.empty() || m_tol <= 0.)
            return;
        m_centre = BoundingBox(wall_pts.empty() ? all : wall_pts).center();
        // The spiral starts from a hole about one line wide at its centre (filled only by gap fill): turned,
        // the hole turns with it, so the samples within two line widths of the centre are not checked.
        const double hole2 = sqr(2. * m_tol / 0.75);
        const size_t stride = std::max<size_t>(1, all.size() / 4000);
        for (size_t i = 0; i < all.size(); i += stride)
            if ((all[i] - m_centre).cast<double>().squaredNorm() >= hole2)
                m_samples.emplace_back(all[i]);
        m_paths = AABBTreeLines::LinesDistancer<Line>(std::move(lines));
        m_ok    = ! m_samples.empty(); // nothing outside the centre hole: no evidence that it may be turned
    }

    bool valid(double angle) const
    {
        if (! m_ok)
            return false;
        for (Point p : m_samples) {
            p.rotate(angle, m_centre);
            if (m_paths.distance_from_lines<false>(p) > m_tol)
                return false;
        }
        return true;
    }
    // Invariant under any turn: the decision has to be taken before the wall, whose end is not known yet.
    bool round() const
    {
        for (const double a : { 0.7, 1.9, 2.8, 3.9, 5.1 })
            if (! valid(a))
                return false;
        return true;
    }
    // Turn that brings `entry` onto the direction of `target` as seen from the centre.
    double angle_to(const Point &entry, const Point &target) const
    {
        const Vec2d e = (entry - m_centre).cast<double>();
        const Vec2d t = (target - m_centre).cast<double>();
        return std::atan2(t.y(), t.x()) - std::atan2(e.y(), e.x());
    }
    std::unique_ptr<ExtrusionEntityCollection> turned(const ExtrusionEntityCollection &eec, double angle) const
    {
        std::unique_ptr<ExtrusionEntityCollection> out(static_cast<ExtrusionEntityCollection *>(eec.clone()));
        for (ExtrusionEntity *ee : out->entities) {
            if (auto *path = dynamic_cast<ExtrusionPath *>(ee))
                path->polyline.rotate(angle, m_centre);
            else if (auto *mp = dynamic_cast<ExtrusionMultiPath *>(ee))
                for (ExtrusionPath &p : mp->paths)
                    p.polyline.rotate(angle, m_centre);
        }
        return out;
    }

private:
    bool                                m_ok  = false;
    double                              m_tol = 0.;
    Point                               m_centre;
    Points                              m_samples;
    AABBTreeLines::LinesDistancer<Line> m_paths;
};

// Entry nearest to `from` among the island's spiral surfaces that cannot be turned (not round): the seam
// of the last wall goes there instead, as the only way left to avoid a travel up to a diameter long.
static bool spiral_surface_entry(const ExtrusionEntitiesPtr &infills, const ExtrusionEntitiesPtr &walls,
                                 const PrintRegionConfig &region_config, const Point &from, Point &entry)
{
    double best = std::numeric_limits<double>::max();
    for (const ExtrusionEntity *ie : infills) {
        const auto *eec = dynamic_cast<const ExtrusionEntityCollection *>(ie);
        if (eec == nullptr || ! is_spiral_surface(*eec, region_config) || SpiralTurn(*eec, walls).round())
            continue;
        const Point &p = eec->entities.front()->first_point();
        if (const double d = (p - from).cast<double>().squaredNorm(); d < best) {
            best  = d;
            entry = p;
        }
    }
    return best < std::numeric_limits<double>::max();
}

// Extrude perimeters: Decide where to put seams (hide or align seams).
std::string GCode::extrude_perimeters(const Print &print, const std::vector<ObjectByExtruder::Island::Region> &by_region, bool is_first_layer, bool is_infill_first, const Point* next_island_target)
{
    GCodeSPProfile::Scope sp_prof_scope(GCodeSPProfile::phPerimeters);
    std::string gcode;
    // Ginger (2026-09-27): le due liste del ponte muro->riempimento valgono per UN'isola. Prima si
    // svuotavano solo all'inizio di un piano: l'isola seguente che arrivava al walk senza piano (nessun
    // riempimento, o un anello prima dell'ultimo) trovava le fermate dell'isola precedente - anche del
    // layer sotto - e le ristampava alla quota corrente. Misurato sullo stool a 3 muri: 292 m di sparse
    // estruso due volte in 172 layer (il pezzo da ~1.85 m di ogni layer ripetuto nel successivo).
    s_sp_infill_walked.clear();
    s_sp_infill_done.clear();
    for (const ObjectByExtruder::Island::Region &region : by_region)
        if (! region.perimeters.empty()) {
            m_config.apply(print.get_print_region(&region - &by_region.front()).config());
            // Ginger Parameter Sweep: the region config just restored profile values for
            // any swept region-level key (wipe_speed) - keep the swept value active.
            if (! m_sweep_gcode_overrides.keys().empty())
                m_config.apply(m_sweep_gcode_overrides);
            // BBS: for first layer, we always print wall firstly to get better bed adhesive force
            // This behaviour is same with cura
            const bool should_print = is_first_layer ? !is_infill_first
                : (m_config.is_infill_first == is_infill_first);
            if (!should_print) continue;
            // Le fermate scelte dal piano di una regione le stampa il walk di QUELLA regione; il walk
            // della regione dopo non deve vederle. Le gia' stampate invece restano fino alla fine
            // dell'isola: servono al router di ogni regione per non ristamparle.
            s_sp_infill_walked.clear();

            // Ginger single-path infill: minimize travel by SEAM PLACEMENT only (no connector, no
            // avoid-crossing detours). EVERY wall loop is started at the point CLOSEST to where the
            // previous loop ended (closest-point chain) -> shortest possible loop-to-loop travel. This
            // is what fixes a holed/ring cross-section: the outer ring and the hole ring (and every
            // extra hole) each start at their nearest approach to the toolhead, so the hop between
            // concentric/adjacent walls is the wall gap instead of a chord across the hole. The LAST
            // wall (innermost, printed right before the infill) is instead pinned to the infill
            // connection point so the wall ends exactly where the single-path infill begins (zero
            // wall->infill travel); that anchor is the infill point nearest the current position and,
            // when given, orients the infill exit toward the next island. last_pos() is re-read each
            // iteration, so it already reflects where the previous loop ended.
            // Ginger (2026-09-27): seam, ordine e walk dei muri sono Seam position = Minimum travels (era
            // continuous_path_mode). seam_position e' per OGGETTO: la config di regione applicata sopra
            // non lo tocca, quindi qui vale quella dell'oggetto applicata in process_layer.
            const bool single_path = m_config.seam_position.value == spMinimumTravels;
            // Hook the last-printed wall onto the single-path infill ONLY when walls precede infill;
            // with is_infill_first the infill is already extruded, so there is nothing to hook to and
            // the wall is just chained by proximity like the others.
            // Ginger (2026-09-27): e il riempimento dev'essere instradato (route_infill). Il piano chiede
            // al router da dove comincera' l'infill e toglie al router le fermate che fa stampare al muro:
            // senza router il riempimento segue il concatenamento normale, il piano punterebbe nel posto
            // sbagliato e le fermate passate al muro verrebbero stampate due volte.
            const bool hook_infill = single_path && m_config.route_infill && ! is_infill_first && ! region.infills.empty();

            // Ginger wall_ribs: the island's closed wall loops were PLANNED into one
            // walk with rib connectors back in PrintObject::generate_wall_ribs (which also carved
            // the rib corridors out of the fill surfaces and anchored each rib to the previous
            // layer so the columns are self-standing). Here we only consume the stored plan: a
            // merge applies when ALL its loop keys (source loop first points - the island holds
            // pointers to the very same ExtrusionLoop objects) are present in this region; the
            // merged loop inherits the role/flow of its source loops and is emitted at the LAST
            // member's position so the wall order and the "last wall hooks onto the infill" seam
            // semantics are preserved. Unmatched entities print as usual.
            ExtrusionEntitiesPtr                        rib_perimeters;
            std::vector<std::unique_ptr<ExtrusionLoop>> rib_owned;
            // Rib anchors of each emitted merged loop (axis midpoints, one per rib): used
            // below to pin the loop's SEAM inside a rib.
            std::map<const ExtrusionEntity*, const Points*> rib_anchors_of;
            const ExtrusionEntitiesPtr*                 perimeters = &region.perimeters;
            // Even a single-loop island can carry a plan: a foundation buttress STUB spliced
            // into its wall (one-key merge), so the gate is on the plans, not the loop count.
            if (m_config.wall_ribs && m_layer != nullptr &&
                ! m_layer->wall_ribs.empty() && ! region.perimeters.empty()) {
                const std::vector<WallRibMerge> &merges = m_layer->wall_ribs;
                std::vector<int> merge_of(region.perimeters.size(), -1);
                std::vector<int> matched(merges.size(), 0);
                std::vector<int> emit_at(merges.size(), -1);
                // A planned key is consumed by AT MOST ONE entity, so a spurious hit can never
                // inflate matched[m] past the plan's size. Counting hits per entity instead let a
                // single stray coincidence look like a broken plan and killed the whole island's
                // ribs - while their corridors had already been carved out of the fill surfaces
                // back in PrintObject::generate_wall_ribs, leaving empty slots in the layer (the
                // stool's first layer: 7 hits against 6 keys, ~200 mm3 of bottom surface missing).
                std::vector<std::vector<char>> key_taken(merges.size());
                std::vector<char>              ambiguous(merges.size(), 0);
                for (size_t m = 0; m < merges.size(); ++ m)
                    key_taken[m].assign(merges[m].loop_keys.size(), 0);
                for (size_t i = 0; i < region.perimeters.size(); ++ i) {
                    // Only closed loops can be plan members: generate_wall_ribs builds the plan
                    // from the island's ExtrusionLoops alone, while Arachne's OPEN beads go into
                    // the obstacle field. Such a bead often starts on a wall loop's first vertex
                    // (both come out of the same skeletal graph), and testing every entity made
                    // that coincidence count as a match. Worse, had the count still added up, the
                    // open bead would have been treated as a consumed member and never printed.
                    if (dynamic_cast<const ExtrusionLoop*>(region.perimeters[i]) == nullptr)
                        continue;
                    const Point fp = region.perimeters[i]->first_point();
                    for (size_t m = 0; m < merges.size() && merge_of[i] < 0; ++ m)
                        for (size_t k = 0; k < merges[m].loop_keys.size(); ++ k)
                            if (merges[m].loop_keys[k] == fp) {
                                // Two distinct loops starting on the same vertex: the key cannot
                                // tell them apart, and consuming the wrong one would print the
                                // other one ON TOP of the merged walk. Flag, never guess.
                                if (key_taken[m][k])
                                    ambiguous[m] = 1;
                                else {
                                    key_taken[m][k] = 1;
                                    merge_of[i]     = int(m);
                                    ++ matched[m];
                                    emit_at[m]      = int(i);
                                }
                                break;
                            }
                }
                bool merged_any = false;
                std::vector<ExtrusionLoop*> merged_loop(merges.size(), nullptr);
                for (size_t m = 0; m < merges.size(); ++ m) {
                    if (matched[m] == 0)
                        continue;
                    // Use the plan only when every source loop is here AND each was identified
                    // unambiguously (guards against island or extruder-override splits). The rib
                    // corridors were carved out of the fill surfaces during slicing and cannot be
                    // given back here, so a drop leaves the rib slots EMPTY - this has to stay a
                    // rare, loud fallback rather than a routine outcome.
                    if (ambiguous[m] != 0 || size_t(matched[m]) != merges[m].loop_keys.size()) {
                        BOOST_LOG_TRIVIAL(warning) << "wall_ribs: planned merge "
                            << (ambiguous[m] != 0 ? "is ambiguous (two wall loops share a start vertex)"
                                                  : "only partially matched")
                            << " at z=" << (m_layer != nullptr ? m_layer->print_z : -1.)
                            << " - printing the loops separately; the carved rib corridors stay unfilled";
                        if (std::getenv("GINGER_RIBS_DEBUG") != nullptr)
                            std::fprintf(stderr, "[RIBSTAT] gcode z=%.2f merge %zu/%zu keys matched%s -> DROPPED at emission\n",
                                         m_layer != nullptr ? m_layer->print_z : -1., size_t(matched[m]), merges[m].loop_keys.size(),
                                         ambiguous[m] != 0 ? " AMBIGUOUS" : "");
                        for (size_t i = 0; i < merge_of.size(); ++ i)
                            if (merge_of[i] == int(m))
                                merge_of[i] = -1;
                        continue;
                    }
                    // Flow-preserving re-emission: Arachne may have split a source loop into
                    // variable-width paths (the wall thickens where two rings approach - measured
                    // 3.2->4.3mm); flattening the merged walk to one uniform flow would underextrude
                    // those stretches by up to a third. Attribute every merged segment back to the
                    // nearest source path (within ~half a bead) and inherit its width/flow; segments
                    // near no source path are the rib links and flow like the DOMINANT source path -
                    // the longest across all merged loops, never whatever short special stretch (a
                    // bridge, an overhang split) some member loop happens to start with. Runs of
                    // equal attribution collapse into one ExtrusionPath, so the common all-uniform
                    // case still emits the single path it always did.
                    Lines                              src_lines;
                    std::vector<const ExtrusionPath *> src_owner;
                    std::vector<float>                 src_w;      // Ginger: larghezza del segmento sorgente
                    bool                               src_var = false;
                    const ExtrusionPath               *dom     = nullptr;
                    double                             dom_len = -1.;
                    for (size_t i = 0; i < region.perimeters.size(); ++ i)
                        if (merge_of[i] == int(m))
                            if (const auto *sl = dynamic_cast<const ExtrusionLoop*>(region.perimeters[i]))
                                for (const ExtrusionPath &p : sl->paths) {
                                    const double plen = p.polyline.length();
                                    if (plen > dom_len) {
                                        dom_len = plen;
                                        dom     = &p;
                                    }
                                    src_var |= p.has_variable_width();
                                    for (size_t j = 1; j < p.polyline.points.size(); ++ j) {
                                        src_lines.emplace_back(p.polyline.points[j - 1], p.polyline.points[j]);
                                        src_owner.emplace_back(&p);
                                        src_w.emplace_back(p.segment_width(j - 1));
                                    }
                                }
                    if (dom == nullptr)
                        continue;
                    const ExtrusionPath &pth = *dom;
                    Points closed = merges[m].merged.points;
                    closed.emplace_back(closed.front());
                    auto merged = std::make_unique<ExtrusionLoop>();
                    if (! src_lines.empty()) {
                        AABBTreeLines::LinesDistancer<Line> src_dist(src_lines);
                        const double tol = 0.6 * scale_(double(pth.width));
                        const ExtrusionPath *cur_attr = nullptr;
                        ExtrusionPath       *cur_path = nullptr;
                        auto start_path = [&](const ExtrusionPath *attr, const Point &pt) {
                            merged->paths.emplace_back(attr != nullptr ? attr->role() : pth.role(),
                                                       attr != nullptr ? attr->mm3_per_mm : pth.mm3_per_mm,
                                                       attr != nullptr ? attr->width : pth.width,
                                                       attr != nullptr ? attr->height : pth.height);
                            cur_path = &merged->paths.back();
                            cur_path->polyline.points.emplace_back(pt);
                            cur_attr = attr;
                        };
                        for (size_t j = 1; j < closed.size(); ++ j) {
                            const Point mid((closed[j - 1] + closed[j]) / 2);
                            auto [d, line_idx, np] = src_dist.distance_from_lines_extra<false>(mid);
                            const ExtrusionPath *attr = std::abs(d) <= tol ? src_owner[size_t(line_idx)] : nullptr;
                            const bool same = cur_path != nullptr &&
                                (attr == cur_attr ||
                                 (attr != nullptr && cur_attr != nullptr &&
                                  attr->role() == cur_attr->role() && attr->width == cur_attr->width &&
                                  attr->height == cur_attr->height && attr->mm3_per_mm == cur_attr->mm3_per_mm));
                            if (! same)
                                start_path(attr, closed[j - 1]);
                            cur_path->polyline.points.emplace_back(closed[j]);
                            // Ginger (2026-10-01): con sorgenti a larghezza variabile ogni segmento prende la
                            // larghezza del segmento sorgente su cui sta (i raccordi nuovi: quella nominale).
                            if (src_var)
                                cur_path->widths.push_back(attr != nullptr ? src_w[size_t(line_idx)] : cur_path->width);
                        }
                        if (src_var)
                            for (ExtrusionPath &mp_ : merged->paths) {
                                if (! mp_.has_variable_width()) mp_.widths.clear();
                                mp_.update_nominal_from_widths();
                            }
                    }
                    if (merged->paths.empty()) {
                        ExtrusionPath path(pth.role(), pth.mm3_per_mm, pth.width, pth.height);
                        path.polyline.points = std::move(closed);
                        merged->paths.emplace_back(std::move(path));
                    }
                    rib_owned.emplace_back(std::move(merged));
                    merged_loop[m] = rib_owned.back().get();
                    if (! merges[m].anchors.empty())
                        rib_anchors_of[merged_loop[m]] = &merges[m].anchors;
                    merged_any     = true;
                }
                if (merged_any) {
                    rib_perimeters.reserve(region.perimeters.size());
                    for (size_t i = 0; i < region.perimeters.size(); ++ i) {
                        const int m = merge_of[i];
                        if (m < 0 || merged_loop[m] == nullptr)
                            rib_perimeters.emplace_back(region.perimeters[i]);
                        else if (int(i) == emit_at[m])
                            rib_perimeters.emplace_back(merged_loop[m]);
                        // other merged members: consumed by the merged loop, emit nothing
                    }
                    perimeters = &rib_perimeters;
                }
            }

            // Ginger (2026-09-07, figure plate 3, layer 127/183): le pareti a CORDONE SINGOLO (Arachne,
            // pezzi aperti da 7-11 mm) stavano PRIMA del walk nella collezione e partivano per prime:
            // il layer cominciava da loro (237 mm di travel) e il walk non era piu' "is_last", quindi
            // niente seam libera. In single path: prima gli anelli chiusi (il walk con i rib), poi i
            // pezzi aperti: quelli con un capo entro la portata del walk sono suoi contatti (stampati
            // passandoci accanto, come per l'infill), gli altri dopo il walk, dal piu' vicino alla testa.
            std::vector<const ExtrusionEntity*> emit_order;
            std::vector<const ExtrusionEntity*> open_pieces;
            for (const ExtrusionEntity *pe : *perimeters) {
                if (single_path && dynamic_cast<const ExtrusionLoop*>(pe) == nullptr)
                    open_pieces.push_back(pe);
                else
                    emit_order.push_back(pe);
            }
            // Ginger (2026-09-07, figure plate 3, layer 33): un ANELLO chiuso (forellino da 22 mm, a
            // 4.6 mm dal loop) e' un contatto del walk come uno sperone: lo stampa il walk passandoci
            // accanto (seam sul vertice di contatto) e si riprende. Assegnato in anticipo al primo
            // anello del giro che lo sfiora (entro 4 cordoni), cosi' `is_last` sa che dopo il walk
            // non resta nulla: prima il loop principale non era "ultimo", niente hook/piano e seam
            // forzata nel rib a qualunque costo (226 mm di cambio layer).
            std::vector<int> claimed_by(emit_order.size(), -1);
            if (single_path)
                for (size_t i = 0; i < emit_order.size(); ++ i) {
                    const auto *li = dynamic_cast<const ExtrusionLoop *>(emit_order[i]);
                    if (li == nullptr || li->paths.empty() || claimed_by[i] >= 0)
                        continue;
                    const double reach = 4. * scale_(double(li->paths.front().width));
                    Points pi;
                    li->collect_points(pi);
                    for (size_t j = i + 1; j < emit_order.size(); ++ j) {
                        if (claimed_by[j] >= 0) continue;
                        const auto *lj = dynamic_cast<const ExtrusionLoop *>(emit_order[j]);
                        if (lj == nullptr) continue;
                        Points pj;
                        lj->collect_points(pj);
                        bool touching = false; // (`near` e' una macro di Windows)
                        for (const Point &a : pi) {
                            for (const Point &b : pj)
                                if ((a - b).cast<double>().norm() <= reach) { touching = true; break; }
                            if (touching) break;
                        }
                        if (touching)
                            claimed_by[j] = int(i);
                    }
                }
            for (size_t i = 0; i < emit_order.size(); ++ i) {
                if (claimed_by[i] >= 0)
                    continue; // stampato dentro il walk dell'anello che lo sfiora
                const ExtrusionEntity* ee       = emit_order[i];
                bool                   is_last  = true;
                for (size_t k = i + 1; k < emit_order.size(); ++ k)
                    if (claimed_by[k] < 0) { is_last = false; break; }
                Point                  seam;
                const Point*           seam_ptr = nullptr;
                bool                   hook_pin = false;
                if (single_path) {
                    const auto rib_it = rib_anchors_of.find(ee);
                    // Ginger (2026-09-07): piano del tour dell'infill (vedi extrude_infill_routed,
                    // plan_start): il miglior punto di ingresso dell'infill dalla testa attuale. Candidato
                    // "entry infill" nel ramo rib, seam diretta nel ramo hook.
                    Point plan_seam;
                    bool  planned = false;
                    {
                        static const bool tour_seam = SinglePathEnv::get().tour_seam;
                        // Ginger (2026-09-08, figure con support, layer 178): anche con un'isola successiva
                        // nello stesso layer si pianifica; la partenza del tour punta alla sua entrata.
                        if (is_last && hook_infill && tour_seam) {
                            ExtrusionEntitiesPtr ex;
                            for (ExtrusionEntity *ie : region.infills)
                                if (ie->role() != erIroning)
                                    ex.emplace_back(ie);
                            const Point h = this->last_pos();
                            s_sp_infill_walked.clear();
                            planned = ! ex.empty() && ! this->extrude_infill_routed(ex, "infill", &h, &plan_seam, nullptr, next_island_target).empty();
                            // Fermate del tour che conviene far stampare al MURO: il walk ci passa
                            // accanto, il router ci arriverebbe con un salto. Costo onesto: si
                            // risparmiano i due salti del tour (entrata e uscita) meno il salto che
                            // resta saltandola, e si paga la deviazione del walk (andata e ritorno
                            // dal vertice, l'anello si entra e si lascia nello stesso punto).
                            const auto *wl_plan = dynamic_cast<const ExtrusionLoop *>(ee);
                            if (planned && s_single_path_planned_tour.valid && s_single_path_planned_tour.stops.size() >= 2 &&
                                wl_plan != nullptr && ! wl_plan->paths.empty()) {
                                const double bead  = scale_(double(wl_plan->paths.front().width));
                                const double reach = 12. * bead;  // oltre, il ponte non e' il muro
                                Points wall_pts;
                                wl_plan->collect_points(wall_pts);
                                // Campioni radi e uscita anticipata: qui serve solo capire QUALI fermate
                                // valgono la pena, il conto vero lo fa la ripianificazione sotto. Con 256
                                // campioni per fermata erano 65 mila distanze a coppia e il piano della
                                // seam del knee passava da 3.2 a 5.9 s.
                                auto sample = [](const ExtrusionEntity *e, Points &out) {
                                    Points pts;
                                    e->collect_points(pts);
                                    const size_t stride = pts.empty() ? 1 : std::max<size_t>(1, pts.size() / 64);
                                    for (size_t k = 0; k < pts.size(); k += stride) out.emplace_back(pts[k]);
                                };
                                const double close_enough = 0.5 * scale_(double(wl_plan->paths.front().width));
                                auto dmin = [close_enough](const Points &a, const Points &b) {
                                    double d = std::numeric_limits<double>::max();
                                    for (const Point &p : a) {
                                        for (const Point &q : b) d = std::min(d, (p - q).cast<double>().norm());
                                        if (d <= close_enough)
                                            break; // piu' vicino di cosi' non cambia la decisione
                                    }
                                    return d;
                                };
                                Points wall_s;
                                {
                                    const size_t stride = wall_pts.empty() ? 1 : std::max<size_t>(1, wall_pts.size() / 128);
                                    for (size_t k = 0; k < wall_pts.size(); k += stride) wall_s.emplace_back(wall_pts[k]);
                                }
                                const auto &stops = s_single_path_planned_tour.stops;
                                std::vector<Points> sp(stops.size());
                                for (size_t k = 0; k < stops.size(); ++ k) sample(stops[k].first, sp[k]);
                                std::vector<const ExtrusionEntity *> cand;
                                double detour = 0.;
                                for (size_t k = 1; k < stops.size(); ++ k) {
                                    // solo anelli chiusi: si entrano e si lasciano nello stesso punto,
                                    // quindi la deviazione del walk e' andata e ritorno e basta
                                    if (dynamic_cast<const ExtrusionLoop *>(stops[k].first) == nullptr)
                                        continue;
                                    // e solo entita' di primo livello: quelle annidate non si possono
                                    // togliere dalla lista per ripianificare
                                    if (std::find(ex.begin(), ex.end(), stops[k].first) == ex.end())
                                        continue;
                                    const double d_wall = dmin(wall_s, sp[k]);
                                    if (d_wall > reach)
                                        continue;
                                    const double d_in = dmin(sp[k - 1], sp[k]);
                                    // Filtro economico PRIMA di pagare la ripianificazione (che su
                                    // un'isola con tante unita' costa quanto il piano, 225 ms sul knee):
                                    // il salto da togliere dev'essere lungo e il guadagno stimato
                                    // evidente. La ripianificazione poi decide davvero.
                                    if (d_in <= 8. * bead || d_in - 2. * d_wall <= 5. * bead)
                                        continue;
                                    cand.emplace_back(stops[k].first);
                                    detour += 2. * d_wall;
                                }
                                // Il conto vero non e' una stima: si RIPIANIFICA il tour senza quelle
                                // fermate e si confrontano i due costi. Con la sola stima (salti del
                                // tour a distanza minima fra insiemi di punti) si spostavano fermate
                                // da 8-22 mm dove il router, ripianificando, trovava un giro peggiore:
                                // 1.18 m di travel in piu' su lightning ml=3.
                                if (! cand.empty()) {
                                    const double c0 = s_single_path_planned_tour.cost;
                                    // Ginger (2026-09-18): il piano libero si SALVA prima di provare la
                                    // variante, come fa gia' il ramo rib con free_plan. La modalita' piano
                                    // di extrude_infill_routed scrive esattamente due cose (*plan_start e
                                    // s_single_path_planned_tour) ed e' funzione pura dei suoi argomenti,
                                    // quindi rimetterlo a posto e' una copia: rilanciarlo, come si faceva
                                    // qui sotto, significa ripagare un piano intero (K build_tour piu' la
                                    // ricostruzione di unita' e campioni dell'isola) per riottenere un
                                    // valore che avevamo gia'. plan_seam non serve salvarlo: la variante
                                    // scrive in plan_seam2.
                                    const SinglePathPlannedTour plan0 = s_single_path_planned_tour;
                                    ExtrusionEntitiesPtr ex2;
                                    for (ExtrusionEntity *ie : ex)
                                        if (std::find(cand.begin(), cand.end(), ie) == cand.end())
                                            ex2.emplace_back(ie);
                                    Point plan_seam2;
                                    const bool ok2 = ! ex2.empty() &&
                                        ! this->extrude_infill_routed(ex2, "infill", &h, &plan_seam2, nullptr, next_island_target).empty();
                                    const double c1 = ok2 ? s_single_path_planned_tour.cost : c0;
                                    if (ok2 && c0 - c1 > detour + 5. * bead) {
                                        s_sp_infill_walked = cand;
                                        plan_seam = plan_seam2;
                                        if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                                            std::fprintf(stderr, "[SPBRIDGE] z=%.1f %zu fermate al muro: piano %.0f -> %.0f mm, deviazione %.0f mm\n",
                                                         this->m_layer ? this->m_layer->print_z : -1., cand.size(),
                                                         c0 * SCALING_FACTOR, c1 * SCALING_FACTOR, detour * SCALING_FACTOR);
                                    } else {
                                        // niente da guadagnare: si rimette il piano originale
                                        s_single_path_planned_tour = plan0;
                                        if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                                            std::fprintf(stderr, "[SPBRIDGE] z=%.1f %zu fermate scartate: piano %.0f -> %.0f mm, deviazione %.0f mm, NON conviene\n",
                                                         this->m_layer ? this->m_layer->print_z : -1., cand.size(),
                                                         c0 * SCALING_FACTOR, c1 * SCALING_FACTOR, detour * SCALING_FACTOR);
                                    }
                                }
                            }
                        }
                    }
                    // Ginger wall ribs: hide the SEAM inside a rib ("punto strategico").
                    // The merged loop is entered and left mid-link, where the start/stop scar is
                    // swallowed between the rib's two touching beads instead of sitting on a
                    // visible wall - and since rib columns are vertical, the seam column hides
                    // with them. This outranks the infill hook below (the seam MUST sit in a rib);
                    // the infill is then chained from this seam by extrude_infill.
                    //
                    // Rib choice: the merged loop is closed, so it is entered AND left at the seam -
                    // the seam prices the whole chain, not just the approach. Cost of a rib anchor =
                    // |head -> rib| + the cheapest infill hook from that rib (entry plus, with a
                    // look-ahead target, exit -> next island), or the straight |rib -> next island|
                    // when no infill follows. Picking merely the rib nearest the head paid the
                    // head->infill diagonal twice on the real part (+37% total travel: approach a
                    // near rib, then cross the whole island to a far infill entry).
                    // Ginger: candidati entry dell'infill del LAYER SUCCESSIVO (i fill sono
                    // gia' tutti calcolati): l'exit di questo layer deve cadere li' vicino,
                    // cosi' fine-infill(N) == seam-wall(N+1) == start-infill(N+1).
                    // Ginger (2026-08-29, code review): raccolti PIGRAMENTE. Il ramo dei rib qui
                    // sotto non li legge, e collect_points materializza ogni punto di ogni fill
                    // del layer sopra prima del campionamento: calcolarli sempre significava
                    // buttarli via per intero su ogni isola con i wall ribs attivi.
                    Points next_layer_pts;
                    bool   next_layer_pts_built = false;
                    auto   next_layer_entries = [&]() -> const Points & {
                        if (! next_layer_pts_built) {
                            next_layer_pts_built = true;
                            if (is_last && hook_infill && m_layer != nullptr && m_layer->upper_layer != nullptr)
                                for (const LayerRegion *lr : m_layer->upper_layer->regions()) {
                                    Points pts;
                                    for (const ExtrusionEntity *ee2 : lr->fills.entities)
                                        ee2->collect_points(pts);
                                    const size_t stride = pts.empty() ? 1 : std::max<size_t>(1, pts.size() / 64);
                                    for (size_t k = 0; k < pts.size(); k += stride)
                                        next_layer_pts.emplace_back(pts[k]);
                                }
                        }
                        return next_layer_pts;
                    };
                    // Ginger (2026-09-26): la preferenza per il rib e' un'opzione (wall_rib_seam);
                    // spenta, la seam del loop fuso segue le regole normali come ogni altro loop.
                    if (m_config.wall_rib_seam && rib_it != rib_anchors_of.end()) {
                        const Points &anchors = *rib_it->second;
                        const Point   cur     = this->last_pos();
                        const bool    chain   = is_last && hook_infill;
                        double best = std::numeric_limits<double>::max();
                        for (const Point &a : anchors) {
                            double cost = (a - cur).cast<double>().norm();
                            double hook;
                            if (chain && infill_connection_min_cost(region.infills, a, next_island_target, hook))
                                cost += hook;
                            else if (is_last && next_island_target != nullptr)
                                cost += (*next_island_target - a).cast<double>().norm();
                            if (cost < best) {
                                best = cost;
                                seam = a;
                            }
                        }
                        // Ginger ("la priorita' e' travel zero; il seam dell'infill si
                        // puo' spostare per avvicinarlo al rib"). L'anello di sparse e' chiuso: entra ed
                        // esce alla seam del muro, quindi il layer FINISCE dove e' cominciato. Il costo di
                        // una seam candidata e' quindi: arrivo (|c - cur|) + aggancio infill + PARTENZA
                        // verso l'ancoraggio di rib piu' vicino del layer sopra (dove il layer dopo vorra'
                        // la sua seam). Candidati: gli ancoraggi dei rib di questo layer, quelli del layer
                        // sopra (seam fuori dal rib qui, dentro il rib domani, travel zero al cambio), e
                        // l'entry dell'infill piu' vicino alla testa. Prima la seam era vincolata ai soli
                        // rib di questo layer: quando la colonna cambiava, 300+ mm al cambio layer
                        // (G-code 12h35m: 38 cambi, 5.9 m).
                        Points next_anchors;
                        if (is_last && m_layer != nullptr && m_layer->upper_layer != nullptr)
                            for (const WallRibMerge &nm : m_layer->upper_layer->wall_ribs)
                                next_anchors.insert(next_anchors.end(), nm.anchors.begin(), nm.anchors.end());
                        auto seam_cost = [&](const Point &c) -> double {
                            double cost = (c - cur).cast<double>().norm();
                            double hook;
                            if (chain && infill_connection_min_cost(region.infills, c, next_island_target, hook))
                                cost += hook;
                            else if (is_last && next_island_target != nullptr)
                                cost += (*next_island_target - c).cast<double>().norm();
                            // GINGER_SP_SEAM_LOOKAHEAD=<peso> del termine di partenza verso il layer sopra.
                            // Misurato (plate 3): peso 1 (arrivo+partenza) cambio layer 14.9 m,
                            // peso 0.01 (prima l'arrivo, il layer sopra come spareggio) 8.5 m, 212 cambi
                            // su 301 sotto 10 mm; travel nello sparse identico. Default 0.01.
                            static const double look_w = SinglePathEnv::get().seam_lookahead;
                            if (! next_anchors.empty() && next_island_target == nullptr)
                                cost += look_w * dist_to_nearest(c, next_anchors);
                            return cost;
                        };
                        best = std::numeric_limits<double>::max();
                        const char *seam_kind = "rib"; bool seam_in_rib = true;
                        // Ginger (2026-09-07): fra le ancore rib decide il TOUR dell'infill (arrivo +
                        // salti + massimo), non arrivo + hook: al layer 3 l'ancora "hook" dava un tour
                        // con un salto da 192 mm.
                        bool rib_planned = false;
                        if (is_last && hook_infill && ! anchors.empty()) {
                            static const bool tour_seam2 = SinglePathEnv::get().tour_seam;
                            if (tour_seam2) {
                                ExtrusionEntitiesPtr ex;
                                for (ExtrusionEntity *ie : region.infills)
                                    if (ie->role() != erIroning)
                                        ex.emplace_back(ie);
                                Point rib_start;
                                const SinglePathPlannedTour free_plan = s_single_path_planned_tour; // valido se `planned`
                                if (! ex.empty() && ! this->extrude_infill_routed(ex, "infill", &cur, &rib_start, &anchors, next_island_target).empty()) {
                                    // Regola di prima, sulla scala del tour: il rib solo se non costa
                                    // travel rispetto all'inizio libero (misurato: rib imposto = seam
                                    // su ancore di fondazione a 355 mm, cambio layer 1.5 -> 7.8 m).
                                    if (planned && free_plan.cost + scale_(0.5) < s_single_path_planned_tour.cost) {
                                        s_single_path_planned_tour = free_plan;
                                    } else {
                                        rib_planned = true;
                                        seam        = rib_start;
                                        best        = seam_cost(rib_start);
                                        planned     = false;
                                    }
                                }
                            }
                        }
                        if (! rib_planned && planned) {
                            seam = plan_seam; best = seam_cost(plan_seam); seam_kind = "entry infill (piano tour)"; seam_in_rib = false;
                        } else if (! rib_planned)
                            for (const Point &a : anchors)
                                if (const double c = seam_cost(a); c < best) { best = c; seam = a; }
                        if (is_last && hook_infill && ! rib_planned && ! planned) {
                            // Con un piano del tour le ancore del layer sopra non concorrono: il loro
                            // costo (arrivo + hook) ignora il tour e al layer 3 vinceva un'ancora da cui
                            // il tour costava 192 mm di salto massimo.
                            if (! planned)
                                for (const Point &a : next_anchors)
                                    if (const double c = seam_cost(a); c + scale_(0.5) < best) { best = c; seam = a; seam_kind = "rib del layer sopra"; seam_in_rib = false; }
                            Point free_seam;
                            if (planned) {
                                if (const double c = seam_cost(plan_seam); c + scale_(0.5) < best) { best = c; seam = plan_seam; seam_kind = "entry infill (piano tour)"; seam_in_rib = false; }
                            } else if (infill_connection_anchor(region.infills, cur, next_island_target, free_seam,
                                                         next_layer_entries().empty() ? nullptr : &next_layer_pts))
                                if (const double c = seam_cost(free_seam); c + scale_(0.5) < best) { best = c; seam = free_seam; seam_kind = "entry infill"; seam_in_rib = false; }
                        }
                        if (! seam_in_rib)
                            hook_pin = true;
                        if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr && ! seam_in_rib)
                            std::fprintf(stderr, "[SPHOOK] seam %s z=%.1f a %.1fmm dalla testa\n", seam_kind,
                                         this->m_layer ? this->m_layer->print_z : -1., (seam - cur).cast<double>().norm() * SCALING_FACTOR);
                        seam_ptr = &seam;
                    } else {
                    // The infill anchor is computed HERE (right before the last wall), so it uses the
                    // real toolhead position AFTER the preceding walls, not a stale pre-walls position;
                    // it picks the infill entry nearest that position (and, with a look-ahead target,
                    // orients the infill exit toward the next island). The last wall is a closed loop
                    // entered and left at its seam, so pinning the seam there makes the wall end exactly
                    // where the infill begins (zero wall->infill travel).
                    if (planned) {
                        // Ginger (2026-09-07): seam del muro sull'inizio del miglior tour dell'infill
                        // (vedi extrude_infill_routed, plan_start).
                        seam     = plan_seam;
                        seam_ptr = &seam;
                        hook_pin = true;
                    } else
                    if (is_last && hook_infill &&
                        infill_connection_anchor(region.infills, this->last_pos(), next_island_target, seam,
                                                 next_layer_entries().empty() ? nullptr : &next_layer_pts)) {
                        if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                            std::fprintf(stderr, "[SPHOOK] pin z=%.1f from=(%.1f,%.1f) seam=(%.1f,%.1f) look=%d\n",
                                         this->m_layer ? this->m_layer->print_z : -1.,
                                         this->last_pos().x() * SCALING_FACTOR, this->last_pos().y() * SCALING_FACTOR,
                                         seam.x() * SCALING_FACTOR, seam.y() * SCALING_FACTOR,
                                         int(next_island_target != nullptr));
                        seam_ptr = &seam;
                        hook_pin = true;
                    } else {
                        // Closest-point chain: start this loop at the point closest to where the previous
                        // loop/island ended. last_pos() is re-read each iteration and split_at() projects
                        // it onto the loop (foot point, not just a vertex), so this is the true minimal
                        // loop-to-loop travel - e.g. the hole ring starts at its nearest approach to the
                        // outer ring instead of a chord across the hole.
                        seam     = this->last_pos();
                        seam_ptr = &seam;
                    }
                    }
                } else if (m_config.wall_rib_seam) {
                    // Ginger (2026-09-26): la seam nel rib SENZA Minimum travels. Con Minimum travels
                    // l'ancora di rib compete con i candidati di travel nel ramo sopra; qui non c'e'
                    // nessun percorso da pianificare, quindi si prende semplicemente l'ancora piu'
                    // vicina alla testa. Nasconde la cicatrice fra i due cordoni del rib, che e' una
                    // delle due cose per cui i rib esistono - l'altra e' togliere il travel fra il muro
                    // esterno e i muri dei fori. hook_pin resta false: non c'e' nessuna giunzione da
                    // proteggere, quindi lo scarf non va soppresso.
                    if (const auto rib_it = rib_anchors_of.find(ee); rib_it != rib_anchors_of.end() && ! rib_it->second->empty()) {
                        const Point cur  = this->last_pos();
                        double      best = std::numeric_limits<double>::max();
                        for (const Point &a : *rib_it->second)
                            if (const double d = (a - cur).cast<double>().norm(); d < best) { best = d; seam = a; }
                        seam_ptr = &seam;
                    }
                }
                // Ginger surface_start_at_wall: a round spiral surface is turned onto the wall end in
                // extrude_infill; one that cannot be turned pulls the seam of the last wall onto its entry
                // instead of starting up to a diameter away. A seam planned by the infill router
                // (hook_pin) already knows where the infill starts.
                if (is_last && ! is_infill_first && ! hook_pin && m_config.surface_start_at_wall &&
                    spiral_surface_entry(region.infills, region.perimeters, m_config, this->last_pos(), seam))
                    seam_ptr = &seam;
                s_single_path_hook_loop = hook_pin;
                // Ginger (figure plate 3, layer 127/183: "aprire il wall se il wall
                // da stampare in cordone singolo ... e' vicino"): uno sperone di wall a cordone singolo
                // attaccato al loop (pezzo aperto con un capo a distanza ~0 dal loop) veniva stampato
                // DOPO il walk, con 94 e 257 mm di travel per raggiungerlo. Ora il walk si sospende al
                // vertice d'attacco: si va alla punta dello sperone (7-11 mm), lo si stampa verso il loop
                // e si riprende il loop dallo stesso vertice. Stessa logica della sospensione infill.
                bool wall_suspended = false;
                bool has_claimed = false;
                for (size_t j = i + 1; j < emit_order.size(); ++ j) if (claimed_by[j] == int(i)) has_claimed = true;
                if (const auto *wl = dynamic_cast<const ExtrusionLoop *>(ee); single_path && wl != nullptr && (! open_pieces.empty() || has_claimed || ! s_sp_infill_walked.empty()) && ! wl->paths.empty()) {
                    ExtrusionLoop lp = *wl;
                    lp.split_at(seam_ptr != nullptr ? *seam_ptr : this->last_pos(), false);
                    struct V { size_t pi, k; };
                    std::vector<V> verts;
                    for (size_t pi = 0; pi < lp.paths.size(); ++ pi)
                        for (size_t k = (pi == 0 ? 0 : 1); k < lp.paths[pi].polyline.points.size(); ++ k)
                            verts.push_back({ pi, k });
                    auto vpt = [&](size_t vi) -> const Point & { return lp.paths[verts[vi].pi].polyline.points[verts[vi].k]; };
                    const double reach = 4. * scale_(double(wl->paths.front().width));
                    struct C { size_t vi, piece; bool attached_first; const ExtrusionEntity *loop_ee; };
                    std::vector<C> contacts;
                    if (verts.size() >= 3)
                        for (size_t j = i + 1; j < emit_order.size(); ++ j)
                            if (claimed_by[j] == int(i)) {
                                Points pj;
                                emit_order[j]->collect_points(pj);
                                double bd = std::numeric_limits<double>::max(); size_t bv = 0;
                                for (size_t vi = 0; vi < verts.size(); ++ vi)
                                    for (const Point &b : pj) {
                                        const double d = (b - vpt(vi)).cast<double>().norm();
                                        if (d < bd) { bd = d; bv = vi; }
                                    }
                                contacts.push_back({ bv, size_t(-1), false, emit_order[j] });
                            }
                    // riempimento portato dentro il walk: contatto al vertice piu' vicino
                    if (verts.size() >= 3)
                        for (const ExtrusionEntity *ie : s_sp_infill_walked) {
                            Points pj;
                            ie->collect_points(pj);
                            const size_t istride = pj.empty() ? 1 : std::max<size_t>(1, pj.size() / 256);
                            double bd = std::numeric_limits<double>::max(); size_t bv = 0;
                            for (size_t vi = 0; vi < verts.size(); ++ vi)
                                for (size_t k = 0; k < pj.size(); k += istride) {
                                    const double d = (pj[k] - vpt(vi)).cast<double>().norm();
                                    if (d < bd) { bd = d; bv = vi; }
                                }
                            contacts.push_back({ bv, size_t(-3), false, ie });
                        }
                    if (verts.size() >= 3)
                        for (size_t j = 0; j < open_pieces.size(); ++ j) {
                            const Point a = open_pieces[j]->first_point(), b = open_pieces[j]->last_point();
                            double bd = reach; size_t bv = std::numeric_limits<size_t>::max(); bool af = true;
                            for (size_t vi = 0; vi < verts.size(); ++ vi) {
                                const double da = (a - vpt(vi)).cast<double>().norm(), db = (b - vpt(vi)).cast<double>().norm();
                                if (da < bd) { bd = da; bv = vi; af = true; }
                                if (db < bd) { bd = db; bv = vi; af = false; }
                            }
                            if (bv != std::numeric_limits<size_t>::max())
                                contacts.push_back({ bv, j, af, nullptr });
                        }
                    if (! contacts.empty()) {
                        std::sort(contacts.begin(), contacts.end(), [](const C &l, const C &r) { return l.vi < r.vi; });
                        const double seam_gap = scale_(m_config.seam_gap.get_abs_value(EXTRUDER_CONFIG(nozzle_diameter)));
                        auto emit_range = [&](size_t v_from, size_t v_to, bool last) {
                            if (v_to <= v_from)
                                return;
                            ExtrusionMultiPath mp;
                            for (size_t pi = verts[v_from].pi; pi <= verts[v_to].pi; ++ pi) {
                                const Points &pts = lp.paths[pi].polyline.points;
                                const size_t k0 = pi == verts[v_from].pi ? verts[v_from].k : 0;
                                const size_t k1 = pi == verts[v_to].pi ? verts[v_to].k : pts.size() - 1;
                                if (k1 <= k0)
                                    continue;
                                // Ginger (2026-10-01): sub_path porta con se' le larghezze per segmento.
                                mp.paths.emplace_back(lp.paths[pi].sub_path(k0, k1));
                            }
                            if (last && m_enable_loop_clipping && seam_gap > 0. && ! mp.paths.empty()) {
                                ExtrusionPath &tail = mp.paths.back();
                                if (tail.polyline.length() > 2. * seam_gap)
                                    tail.clip_end(seam_gap);
                                else
                                    mp.paths.pop_back();
                            }
                            if (! mp.paths.empty())
                                gcode += this->extrude_multi_path(mp, "perimeter", -1.);
                        };
                        std::vector<size_t> consumed;
                        size_t v_start = 0;
                        for (const C &c : contacts) {
                            emit_range(v_start, c.vi, false);
                            v_start = c.vi;
                            if (c.piece == size_t(-3)) {
                                // Riempimento: entrato e lasciato dal punto piu' vicino alla testa,
                                // che qui e' il vertice del muro. Il router poi lo salta.
                                if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                                    std::fprintf(stderr, "[SPBRIDGE] z=%.1f walk sospeso al vertice %zu/%zu per il riempimento (%.1f mm)\n",
                                                 this->m_layer ? this->m_layer->print_z : -1., c.vi, verts.size(),
                                                 c.loop_ee->length() * SCALING_FACTOR);
                                gcode += this->extrude_entity(*c.loop_ee, "infill");
                                s_sp_infill_done.push_back(c.loop_ee);
                                continue;
                            }
                            if (c.loop_ee != nullptr) {
                                // Anello vicino: entrato e lasciato sul punto piu' vicino al vertice di contatto.
                                const Point at = vpt(c.vi);
                                if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                                    std::fprintf(stderr, "[SPWALL] z=%.1f walk sospeso al vertice %zu/%zu per un anello di %.1f mm\n",
                                                 this->m_layer ? this->m_layer->print_z : -1., c.vi, verts.size(), c.loop_ee->length() * SCALING_FACTOR);
                                gcode += this->extrude_entity(*c.loop_ee, "perimeter", -1., region.perimeters, &at);
                                continue;
                            }
                            std::unique_ptr<ExtrusionEntity> pc(open_pieces[c.piece]->clone());
                            if (c.attached_first && pc->can_reverse())
                                pc->reverse(); // dalla punta verso il loop: la fine dello sperone e' sul vertice
                            if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                                std::fprintf(stderr, "[SPWALL] z=%.1f walk sospeso al vertice %zu/%zu per uno sperone di %.1f mm\n",
                                             this->m_layer ? this->m_layer->print_z : -1., c.vi, verts.size(), pc->length() * SCALING_FACTOR);
                            gcode += this->extrude_entity(*pc, "perimeter", -1., region.perimeters, nullptr);
                            consumed.push_back(c.piece);
                        }
                        emit_range(v_start, verts.size() - 1, true);
                        std::sort(consumed.begin(), consumed.end(), std::greater<size_t>());
                        for (size_t j : consumed)
                            open_pieces.erase(open_pieces.begin() + j);
                        wall_suspended = true;
                    }
                }
                if (! wall_suspended)
                    gcode += this->extrude_entity(*ee, "perimeter", -1., region.perimeters, seam_ptr);
                s_single_path_hook_loop = false;
            }
            // Pezzi aperti (cordone singolo) dopo il walk, dal piu' vicino alla testa.
            while (! open_pieces.empty()) {
                const Point cur = this->last_pos();
                size_t best = 0; double bd = std::numeric_limits<double>::max();
                for (size_t k = 0; k < open_pieces.size(); ++ k) {
                    const double d = std::min((open_pieces[k]->first_point() - cur).cast<double>().norm(),
                                              (open_pieces[k]->last_point()  - cur).cast<double>().norm());
                    if (d < bd) { bd = d; best = k; }
                }
                gcode += this->extrude_entity(*open_pieces[best], "perimeter", -1., region.perimeters, nullptr);
                open_pieces.erase(open_pieces.begin() + best);
            }
        }
    return gcode;
}

// Ginger single-path infill router (route_infill): print the island's infill as ONE spatial
// chain instead of feature-grouped blocks. Units = the individual continuous paths/loops (sortable
// collections are flattened, no_sort collections stay atomic), routed greedy nearest-entry, plus
// LOOP SUSPENSION: while a closed loop (connected sparse) is being laid down and it passes within
// `touch` of another unprinted unit (a solid divider, a pocket of sparse behind it, a top patch),
// the loop is interrupted right there, the touching cluster is printed (chained on by touch), the
// head returns to the interruption point and the loop is completed. Without this, the big ring
// loop is finished first and the head then travels back across the island to the pocket it passed
// right next to (measured on the real part: 263mm + 49mm at Z=652 for a pocket the loop touches).
std::string GCode::extrude_infill_routed(const ExtrusionEntitiesPtr &extrusions, const char *extrusion_name, const Point *plan_head, Point *plan_start, const Points *plan_candidates, const Point *plan_next)
{
    GCodeSPProfile::Scope sp_prof_scope(plan_start != nullptr ? GCodeSPProfile::phSeamPlan : GCodeSPProfile::phInfillRouted);
    std::string gcode;
    struct Unit {
        const ExtrusionEntity *ee;
        const ExtrusionLoop   *loop;   // != nullptr for closed loops (free entry anywhere)
        bool                   atomic; // no_sort collection: stored order, entered at first_point
        bool                   done;
        // surface_start_at_wall surface (is_surface_from_wall): entered only at first_point, never
        // reversed; its last point is the centre of the island
        bool                   fixed = false;
    };
    std::vector<Unit> units;
    // Costo "proprio" di ogni corta = deviazione e ritorno dal vertice piu' vicino del maggiore
    // sospendibile piu' vicino (2 d). E' il metro di paragone della catena adattiva.
    std::vector<double> own_cost;
    std::vector<bool>   is_major; // riempito dopo la costruzione delle unita'
    std::function<void(const ExtrusionEntity *)> flatten = [&](const ExtrusionEntity *e) {
        // gia' stampata dalla camminata del muro come contatto (s_sp_infill_done): il router non
        // la vede. Il piano invece le vede tutte, e' lui che decide quali spostare.
        if (plan_start == nullptr && ! s_sp_infill_done.empty() &&
            std::find(s_sp_infill_done.begin(), s_sp_infill_done.end(), e) != s_sp_infill_done.end())
            return;
        if (const auto *c = dynamic_cast<const ExtrusionEntityCollection *>(e)) {
            if (c->entities.empty())
                return;
            if (c->no_sort && sp_entity_has_ends(c)) {
                units.push_back({ e, nullptr, true, false, is_surface_from_wall(*c, m_config, false) });
                return;
            }
            // Ginger (2026-09-08, knee z=163.8): una collezione ORDINABILE i cui path si concatenano
            // capo a capo (variable_width spezza un cordone Arachne in decine di ExtrusionPath da
            // 1-2 mm) e' UN cordone: entrata da un capo o dall'altro, non 434 fermate del tour
            // (18 s di piano della seam su un layer). Resta atomica, come una collezione no_sort.
            bool chained = c->entities.size() >= 2;
            for (size_t k = 0; chained && k < c->entities.size(); ++ k) {
                const auto *pth = dynamic_cast<const ExtrusionPath *>(c->entities[k]);
                if (pth == nullptr || (k > 0 && (c->entities[k]->first_point() - c->entities[k - 1]->last_point()).cast<double>().norm() > scale_(0.2)))
                    chained = false;
            }
            if (chained) {
                units.push_back({ e, nullptr, true, false });
                return;
            }
            for (const ExtrusionEntity *ch : c->entities)
                flatten(ch);
            return;
        }
        units.push_back({ e, dynamic_cast<const ExtrusionLoop *>(e), false, false });
    };
    for (const ExtrusionEntity *ee : extrusions)
        flatten(ee);

    // Ginger (2026-09-07): un'unita' LUNGA (anello chiuso o path aperto, > 40 touch) non entra nei
    // cluster ne' nei contatti: stampata intera dentro una sospensione perderebbe le proprie
    // sospensioni. Prima valeva solo per gli anelli; la spazzata monotonica del bottom (un path
    // aperto da metri) veniva risucchiata intera nel cluster della prima toppa.
    // Per i PATH APERTI conta l'ESTENSIONE (distanza fra i due capi = costo del ritorno al vertice di
    // sospensione dopo l'assorbimento), non la lunghezza: una toppa di top da 400 mm con i capi a
    // 30 mm e' assorbibile (ritorno corto), una banda diagonale del bottom da 400 mm con i capi a
    // 80 mm no (misurato: la lunghezza > 40 touch escludeva i top lunghi dai contatti, +4.7 m).
    // Sopra 400 touch (~3 m) e' comunque maggiore: stampata intera dentro una sospensione perderebbe
    // le proprie dita.
    static const double ext_w_g   = SinglePathEnv::get().extent_w;
    static const double reach_w_g = SinglePathEnv::get().touch_w;
    auto long_unit = [](const Unit &u, double touch) -> bool {
        if (u.loop != nullptr)
            return u.loop->paths.size() == 1 && u.loop->length() > 40. * touch;
        const auto *path = dynamic_cast<const ExtrusionPath *>(u.ee);
        if (path == nullptr && ! u.atomic)
            return false;
        // Path aperto o collezione atomica (top monotonico): estensione fra i capi o lunghezza.
        const double extent = (u.ee->last_point() - u.ee->first_point()).cast<double>().norm();
        double len = 0.;
        if (u.atomic) {
            std::function<double(const ExtrusionEntity *)> ee_len = [&](const ExtrusionEntity *e) -> double {
                if (const auto *c = dynamic_cast<const ExtrusionEntityCollection *>(e)) { // length() lancia sulle collezioni
                    double l = 0.;
                    for (const ExtrusionEntity *ch : c->entities) l += ee_len(ch);
                    return l;
                }
                return e->length();
            };
            len = ee_len(u.ee);
        } else
            len = u.ee->length();
        return extent > ext_w_g * touch / 4. || len > 400. * touch;
    };

    // Entry cost of a unit from `from`: loops may be entered anywhere (free seam), open paths at
    // either end, atomic collections only at their stored front.
    auto entry_cost = [](const Unit &u, const Point &from) -> double {
        if (u.loop != nullptr) {
            double best = std::numeric_limits<double>::max();
            for (const ExtrusionPath &p : u.loop->paths)
                for (const Point &pt : p.polyline.points)
                    best = std::min(best, (pt - from).cast<double>().norm());
            return best;
        }
        // Ginger (figure plate 3, layer 172): una collezione monotonica (top)
        // si puo' entrare anche dalla FINE, stampandone una copia rovesciata (ordine specchiato:
        // ancora monotonico, ogni linea al contrario). Con il solo primo punto, i top con l'inizio
        // dal lato lontano dalla parete non avevano contatto con l'anello e finivano in catena
        // top -> top a fine layer (239 + 85 + 89 mm su un layer).
        if (u.fixed)
            return (u.ee->first_point() - from).cast<double>().norm();
        return std::min((u.ee->first_point() - from).cast<double>().norm(),
                        (u.ee->last_point()  - from).cast<double>().norm());
    };

    // Emit one unit from the current position; open paths pick the nearer end (reversed owned copy,
    // the shared print data is never mutated), loops split at the current position inside
    // extrude_loop, atomic collections print in stored order.
    std::function<void(Unit &)>            emit_unit;
    std::function<void(double, int, const Point *)> route_cluster;
    std::function<void(Unit &, bool, int)> emit_suspended;
    // Ginger (2026-09-07): sospensione ANNIDATA. Un contatto (o un membro del cluster) non si stampa
    // piu' intero: si stampa con le proprie sospensioni, fino a profondita' kMaxDepth (poi intero).
    // E' la visita in profondita' del grafo di adiacenza: si stampa cio' che si sfiora e si torna.
    // Senza annidamento un top lungo assorbito da un anello perdeva le sue toppe, e le bande del
    // bottom del layer 2 assorbite da una vicina lasciavano le proprie dita per la fine del layer.
    static const int kMaxDepth = SinglePathEnv::get().depth;
    auto nearer_from_end = [this](const Unit &u) -> bool {
        if (u.loop != nullptr || u.fixed) return false;
        const Point c = this->last_pos();
        return (u.ee->last_point() - c).cast<double>().squaredNorm() < (u.ee->first_point() - c).cast<double>().squaredNorm();
    };
    emit_unit = [this, &gcode, extrusion_name, &units](Unit &u) {
        u.done = true;
        if (u.atomic) {
            const auto *eec = static_cast<const ExtrusionEntityCollection *>(u.ee);
            const Point cur = this->last_pos();
            double width = 0.;
            for (const ExtrusionEntity *ee : eec->entities)
                if (const auto *pp = dynamic_cast<const ExtrusionPath *>(ee)) { width = double(pp->width); break; }
            static const bool udbg = SinglePathEnv::get().route_dbg;
            if (udbg) {
                size_t left = 0;
                for (const Unit &v : units) if (! v.done) ++ left;
                const BoundingBox bb = eec->polygons_covered_by_width().empty() ? BoundingBox() : get_extents(eec->polygons_covered_by_width());
                std::fprintf(stderr, "[ROUTE] z=%.1f atomica: %zu entita', w=%.2f, bbox (%.0f,%.0f)-(%.0f,%.0f), capi (%.0f,%.0f)/(%.0f,%.0f), testa (%.0f,%.0f), restano %zu\n",
                             this->m_layer != nullptr ? this->m_layer->print_z : 0., eec->entities.size(), width,
                             bb.min.x() * SCALING_FACTOR, bb.min.y() * SCALING_FACTOR, bb.max.x() * SCALING_FACTOR, bb.max.y() * SCALING_FACTOR,
                             u.ee->first_point().x() * SCALING_FACTOR, u.ee->first_point().y() * SCALING_FACTOR,
                             u.ee->last_point().x() * SCALING_FACTOR, u.ee->last_point().y() * SCALING_FACTOR,
                             cur.x() * SCALING_FACTOR, cur.y() * SCALING_FACTOR, left);
            }
            const bool from_end = ! u.fixed && (u.ee->last_point() - cur).cast<double>().squaredNorm() <
                                               (u.ee->first_point() - cur).cast<double>().squaredNorm();
            ExtrusionEntityCollection seq = from_end ? ExtrusionEntityCollection(*eec) : eec->chained_path_from(cur);
            if (&seq != eec && from_end)
                seq.reverse();
            // (La sospensione fra le linee di una collezione atomica e' stata provata e tolta: sul knee
            // ogni solido interno tirava dentro i vicini dopo OGNI linea, solido -> solido 5.9 -> 47 m.)
            for (const ExtrusionEntity *ee : seq.entities)
                gcode += this->extrude_entity(*ee, extrusion_name);
            return;
        }
        const Point cur = this->last_pos();
        if (u.loop == nullptr && u.ee->can_reverse() &&
            (u.ee->last_point() - cur).cast<double>().squaredNorm() <
            (u.ee->first_point() - cur).cast<double>().squaredNorm()) {
            std::unique_ptr<ExtrusionEntity> rev(u.ee->clone());
            rev->reverse();
            gcode += this->extrude_entity(*rev, extrusion_name);
        } else
            gcode += this->extrude_entity(*u.ee, extrusion_name);
    };

    // Print every unit reachable from the current position through a chain of touches (each hop
    // <= touch). Loops inside a cluster print whole - no nested suspension, bounded complexity.
    // Ginger (2026-09-08): catena ADATTIVA. Dopo un contatto la testa e' a `cur`, il vertice di
    // ripresa e' `anchor`. La prossima unita' v si incatena se stamparla da qui e tornare costa
    // meno che tornare ora e deviare di nuovo per lei: d(cur, v.in) + d(v.out, anchor) <=
    // d(cur, anchor) + 2 d(v.in, anchor). Il touch (4 w) resta come corsia veloce.
    route_cluster = [&units, &entry_cost, &emit_suspended, &long_unit, &nearer_from_end, &own_cost, &is_major, this](double touch, int depth, const Point *anchor) {
        for (;;) {
            const Point cur  = this->last_pos();
            Unit       *best = nullptr;
            double      bd   = std::numeric_limits<double>::max();
            for (Unit &u : units)
                if (! u.done) {
                    // Ginger (figure plate 3, layer 172): un anello chiuso
                    // LUNGO adiacente al punto di sospensione entrava nel cluster e veniva stampato
                    // intero (2308 mm) senza le sue sospensioni: i top lungo il suo percorso
                    // restavano per la fine del layer, in catena (239 + 85 + 89 mm di travel).
                    // Gli anelli lunghi tornano al giro principale, che li sospende a sua volta.
                    // Soglia 40 touch (~300 mm): a 10 touch (76 mm) un anellino da 83 mm accanto a un
                    // top restava fuori da cluster e contatti e finiva per ultimo con 286 mm di travel
                    // (12h26m, layer 60).
                    if (depth >= kMaxDepth && long_unit(u, touch))
                        continue;
                    const double d = entry_cost(u, cur);
                    // Catena adattiva: v si incatena se il costo marginale di prenderla ORA
                    // (andata da qui + ritorno al vertice - il ritorno che avrei fatto comunque) non
                    // supera il suo costo proprio (deviazione e ritorno dal SUO maggiore piu' vicino).
                    // Prima versione (confronto col ritorno a questo vertice) incatenava tutto:
                    // 35 -> 180 m sul piatto 3.
                    bool ok = d <= touch;
                    const size_t ui = size_t(&u - units.data());
                    if (! ok && anchor != nullptr && ! is_major[ui] && ui < own_cost.size() && own_cost[ui] < std::numeric_limits<double>::max()) {
                        Point vout;
                        if (u.loop != nullptr) {
                            double best = std::numeric_limits<double>::max();
                            for (const ExtrusionPath &pp : u.loop->paths) for (const Point &pt : pp.polyline.points) { const double dd = (pt - cur).cast<double>().norm(); if (dd < best) { best = dd; vout = pt; } }
                        } else {
                            const bool from_last = ! u.fixed && (u.ee->last_point() - cur).cast<double>().squaredNorm() < (u.ee->first_point() - cur).cast<double>().squaredNorm();
                            vout = from_last ? u.ee->first_point() : u.ee->last_point();
                        }
                        const double da = (cur - *anchor).cast<double>().norm();
                        ok = d + (vout - *anchor).cast<double>().norm() - da <= own_cost[ui];
                    }
                    if (ok && d <= bd) { bd = d; best = &u; }
                }
            if (best == nullptr)
                return;
            emit_suspended(*best, nearer_from_end(*best), depth);
        }
    };

    // Ginger (figure plate 3, layer 1-2: "un travel di 317 mm ai primi layer e'
    // la prima causa di layer shift"): l'ordine delle unita' non e' piu' il greedy "entrata piu'
    // vicina" ma un TOUR (greedy di partenza + or-opt / 2-opt con orientamento, costo = somma dei
    // salti + salto massimo). Il bottom del layer 2 e' un corpo da 22 m piu' bande diagonali da 1-6 m
    // fra le tacche del fianco: il greedy partiva dalla banda accanto alla seam, risaliva fino in
    // alto e lasciava il corpo per ultimo (253-317 mm di ritorno). Il tour lo mette al suo posto nella
    // catena. Le sospensioni (toppe assorbite lungo il cammino) restano: un'unita' gia' stampata e'
    // saltata. GINGER_SP_TOUR=0 torna al greedy.
    struct Stop { Unit *u; bool rev; };
    // Larghezza di un'unita' (per touch/reach) e classificazione "maggiore": atomica o lunga
    // (> 40 touch). Solo le maggiori entrano nel tour; le corte restano al greedy e alle sospensioni
    // (misurato: il tour su TUTTE le unita' mette in sequenza anche le toppe che le sospensioni
    // avrebbero assorbito lungo l'anello: 35.6 -> 71.7 m di travel sul piatto 3).
    std::function<double(const ExtrusionEntity *)> ee_width = [&](const ExtrusionEntity *e) -> double {
        if (const auto *pth = dynamic_cast<const ExtrusionPath *>(e)) return double(pth->width);
        if (const auto *mp = dynamic_cast<const ExtrusionMultiPath *>(e)) return mp->paths.empty() ? 0. : double(mp->paths.front().width);
        if (const auto *lp = dynamic_cast<const ExtrusionLoop *>(e)) return lp->paths.empty() ? 0. : double(lp->paths.front().width);
        if (const auto *c = dynamic_cast<const ExtrusionEntityCollection *>(e))
            for (const ExtrusionEntity *ch : c->entities) { const double w = ee_width(ch); if (w > 0.) return w; }
        return 0.;
    };
    GCodeSPProfile::Scope *sp_prof_prep = GCodeSPProfile::enabled() ? new GCodeSPProfile::Scope(GCodeSPProfile::phRoutedPrep) : nullptr;
    is_major.assign(units.size(), false);
    for (size_t i = 0; i < units.size(); ++ i)
        is_major[i] = long_unit(units[i], 4. * scale_(ee_width(units[i].ee)));
    std::vector<Stop> tour;
    static const bool use_tour = SinglePathEnv::get().tour;
    // Sampled points of every unit (loops: entry anywhere).
    std::vector<Points> samples(units.size());
    for (size_t i = 0; i < units.size(); ++ i) {
        Points pts;
        units[i].ee->collect_points(pts);
        const size_t stride = std::max<size_t>(1, pts.size() / 512);
        for (size_t k = 0; k < pts.size(); k += stride)
            samples[i].emplace_back(pts[k]);
        if (! pts.empty() && (pts.size() - 1) % stride != 0)
            samples[i].emplace_back(pts.back());
    }
    // Ginger (2026-09-09): confrontare due unita' voleva dire 512 campioni per 512, cioe' 262 mila
    // distanze a coppia (assorbibilita' 1.0 s e decisioni 2.6 s sul knee). Qui i campioni di ogni
    // unita' si ordinano per x UNA volta e la distanza minima da un punto si cerca a partire dalla
    // sua x, fermandosi appena lo scarto in x da solo supera il migliore: stesso minimo e stesso
    // campione della scansione lineare (a parita' di distanza vince l'indice originale piu' basso,
    // che e' quello che teneva il `<` del ciclo). Le bbox dei campioni fanno da prefiltro.
    struct SPt { Point p; uint32_t idx; };
    std::vector<std::vector<SPt>> sorted_samples(units.size());
    std::vector<char>             sorted_built(units.size(), 0);
    auto sorted_of = [&](size_t i) -> const std::vector<SPt> & {
        if (! sorted_built[i]) {
            sorted_built[i] = 1;
            sorted_samples[i].reserve(samples[i].size());
            for (uint32_t k = 0; k < uint32_t(samples[i].size()); ++ k)
                sorted_samples[i].push_back({ samples[i][k], k });
            std::sort(sorted_samples[i].begin(), sorted_samples[i].end(), [](const SPt &a, const SPt &b) {
                if (a.p.x() != b.p.x()) return a.p.x() < b.p.x();
                if (a.p.y() != b.p.y()) return a.p.y() < b.p.y();
                return a.idx < b.idx;
            });
        }
        return sorted_samples[i];
    };
    std::vector<BoundingBox> sbb(units.size());
    for (size_t i = 0; i < units.size(); ++ i)
        for (const Point &q : samples[i])
            sbb[i].merge(q);
    auto bb_dist = [](const BoundingBox &bb, const Point &q) -> double {
        const double dx = std::max(0., std::max(double(bb.min.x()) - double(q.x()), double(q.x()) - double(bb.max.x())));
        const double dy = std::max(0., std::max(double(bb.min.y()) - double(q.y()), double(q.y()) - double(bb.max.y())));
        return std::sqrt(dx * dx + dy * dy);
    };
    auto bb_gap = [](const BoundingBox &a, const BoundingBox &b) -> double {
        const double dx = std::max(0., std::max(double(a.min.x()) - double(b.max.x()), double(b.min.x()) - double(a.max.x())));
        const double dy = std::max(0., std::max(double(a.min.y()) - double(b.max.y()), double(b.min.y()) - double(a.max.y())));
        return std::sqrt(dx * dx + dy * dy);
    };
    // Aggiorna (best2, best_idx, best_pt) con il campione piu' vicino a q, guardando solo quelli
    // che possono migliorare il record. Il pareggio si spezza sull'indice originale, come prima.
    auto nearest_sample = [](const std::vector<SPt> &S, const Point &q, double &best2, uint32_t &best_idx, Point &best_pt) {
        auto consider = [&](const SPt &sp) {
            const double d2 = (sp.p - q).cast<double>().squaredNorm();
            if (d2 < best2 || (d2 == best2 && sp.idx < best_idx)) { best2 = d2; best_idx = sp.idx; best_pt = sp.p; }
        };
        size_t lo = size_t(std::lower_bound(S.begin(), S.end(), q.x(),
                           [](const SPt &sp, coord_t x) { return sp.p.x() < x; }) - S.begin());
        for (size_t k = lo; k < S.size(); ++ k) {
            const double dx = double(S[k].p.x()) - double(q.x());
            if (dx * dx > best2)
                break; // oltre non puo' esserci un pari merito con indice piu' basso
            consider(S[k]);
        }
        for (size_t k = lo; k-- > 0; ) {
            const double dx = double(S[k].p.x()) - double(q.x());
            if (dx * dx > best2)
                break;
            consider(S[k]);
        }
    };
    // Una corta che sta entro `reach` da una maggiore SOSPENDIBILE ancora da stampare (anello a un
    // path o path aperto) non va in greedy: la stampera' la sospensione, con ritorno corto.
    // (Layer 31: 6 toppe corte in catena greedy 58+121+239+144 mm prima dell'anello che le
    // avrebbe assorbite tutte a costo ~0.)
    auto suspendable = [](const Unit &u) -> bool {
        if (u.loop != nullptr) return u.loop->paths.size() == 1;
        return ! u.atomic && dynamic_cast<const ExtrusionPath *>(u.ee) != nullptr;
    };
    auto absorbable = [&](const Unit &sh) -> bool {
        const size_t si = size_t(&sh - units.data());
        Points entries;
        if (sh.loop != nullptr)
            entries = samples[si];
        else {
            entries.emplace_back(sh.ee->first_point());
            if (! sh.fixed)
                entries.emplace_back(sh.ee->last_point());
        }
        if (entries.empty())
            return false;
        BoundingBox ebb;
        for (const Point &q : entries)
            ebb.merge(q);
        for (size_t j = 0; j < units.size(); ++ j)
            if (is_major[j] && ! units[j].done && suspendable(units[j])) {
                const double reach = reach_w_g * scale_(ee_width(units[j].ee));
                if (bb_gap(ebb, sbb[j]) > reach)
                    continue; // nessun campione puo' stare entro reach
                const std::vector<SPt> &S = sorted_of(j);
                double   best2 = std::numeric_limits<double>::max();
                uint32_t bi    = std::numeric_limits<uint32_t>::max();
                Point    bp;
                for (const Point &e : entries) {
                    nearest_sample(S, e, best2, bi, bp);
                    if (std::sqrt(best2) <= reach)
                        return true; // stesso confronto di prima, sulla stessa distanza
                }
            }
        return false;
    };
    // Campioni ridotti per la geometria del tour (<= 128 punti per anello, ~20 mm su un anello di
    // 2.5 m): il tour decide un ordine, non un vertice; i 512 campioni fini restano per contatti,
    // assorbimenti e per il punto di inizio del piano (misurato: a 24 campioni l'inizio pianificato
    // cadeva fino a 40 mm dalla testa e i cambi layer dello stool passavano da 1 a 115).
    std::vector<Points> tour_samples(units.size());
    for (size_t i = 0; i < units.size(); ++ i) {
        const size_t stride = std::max<size_t>(1, samples[i].size() / 128);
        for (size_t k = 0; k < samples[i].size(); k += stride)
            tour_samples[i].emplace_back(samples[i][k]);
    }
    // Entry cost of a stop from `from`; `exit` receives where the head ends up.
    auto stop_cost = [&](const Stop &st, const Point &from, Point &exit) -> double {
        const size_t i = size_t(st.u - units.data());
        if (st.u->loop != nullptr) {
            double best = std::numeric_limits<double>::max();
            for (const Point &pt : tour_samples[i]) {
                const double d = (pt - from).cast<double>().norm();
                if (d < best) { best = d; exit = pt; }
            }
            return best;
        }
        const Point a = st.rev ? st.u->ee->last_point() : st.u->ee->first_point();
        exit = st.rev ? st.u->ee->first_point() : st.u->ee->last_point();
        return (a - from).cast<double>().norm();
    };
    // Fermate del tour: le maggiori piu' le corte che nessuna maggiore sospendibile puo' assorbire
    // (layer 1: due toppe sulla punta del braccio a 60-70 mm da ogni banda restavano per ultime,
    // 250 mm di ritorno).
    // Ginger (2026-09-08, figure con support, layer 101 e 148-170): un'unita' corta FUORI reach da
    // ogni maggiore sospendibile (un top da 6 mm a 100 mm dallo sparse, il tronco del support a
    // 30-50 mm dal wall) finiva nel tour, dove un anello e' UNA fermata con uscita = entrata: la
    // fermata costava il viaggio intero dalla seam (346 e 427 mm, per ultima). Regola adattiva:
    // se il maggiore sospendibile piu' vicino e' piu' vicino di qualunque altra fermata del tour,
    // l'unita' gli viene ASSEGNATA e diventa un suo contatto anche oltre reach (costo 2 d contro
    // il viaggio della fermata).
    // Ginger ("le N cordoni non hanno senso su 1 m^2, serve una versione
    // adattiva"): niente soglie. Ogni unita' corta e' o CONTATTO di un maggiore sospendibile (costo
    // = deviazione dal vertice piu' vicino e ritorno) o FERMATA del tour (costo = inserimento nel
    // tour dei maggiori): vince il costo minore, misurato in mm su questo layer. Il reach (12 w)
    // resta solo come corsia veloce per le unita' addossate a un maggiore.
    delete sp_prof_prep;
    std::vector<char> absorb_reach(units.size(), 0);
    { GCodeSPProfile::Scope sp_prof_abs(GCodeSPProfile::phRoutedAbsorb);
    for (size_t i = 0; i < units.size(); ++ i)
        absorb_reach[i] = ! is_major[i] && absorbable(units[i]);
    }
    std::vector<int>  assigned(units.size(), -1);
    std::vector<bool> in_tour(units.size(), false);
    for (size_t i = 0; i < units.size(); ++ i)
        in_tour[i] = is_major[i];
    // Costruzione del tour dalla testa `head` (greedy + ricerca locale); sum_out/mx_out = somma e
    // massimo dei salti. Usata sia per l'emissione sia per il PIANO della seam (plan_start).
    auto build_tour = [&](const Point &head, std::vector<Stop> &tour_out, bool dbg, double &sum_out, double &mx_out, Point &end_out) {
        GCodeSPProfile::Scope sp_prof_scope(GCodeSPProfile::phRoutedTour);
        tour_out.clear();
        auto tour_cost = [&](const std::vector<Stop> &t) -> double {
            Point  pp = head, e;
            double sum = 0., mx = 0.;
            for (const Stop &st : t) {
                const double d = stop_cost(st, pp, e);
                sum += d; mx = std::max(mx, d); pp = e;
            }
            return sum + mx;
        };
        // Greedy start over the majors (nearest entry from the running head).
        std::vector<bool> gtaken(units.size(), false);
        size_t n_major = 0;
        for (size_t i = 0; i < units.size(); ++ i) if (in_tour[i]) ++ n_major;
        Point gp = head;
        for (size_t n = 0; n < n_major; ++ n) {
            Stop   best { nullptr, false };
            Point  best_exit;
            double bd = std::numeric_limits<double>::max();
            for (size_t i = 0; i < units.size(); ++ i)
                if (in_tour[i] && ! gtaken[i])
                    for (int r = 0; r < (units[i].loop != nullptr || units[i].fixed ? 1 : 2); ++ r) {
                        Point e;
                        const Stop st { &units[i], r == 1 };
                        const double d = stop_cost(st, gp, e);
                        if (d < bd) { bd = d; best = st; best_exit = e; }
                    }
            gtaken[size_t(best.u - units.data())] = true;
            tour_out.push_back(best);
            gp = best_exit;
        }
        // Ricerca locale (2026-09-08, misurato dalla sessione parallela sul knee: build_tour = 1139 s
        // su 1145 s di export, 5 ore sul piatto 3 forzato a concentrico). Prima ogni candidato
        // (6 n^2 per passata) ricostruiva il tour e lo ricostava in O(n x campioni) con copie di
        // vettori. Ora i punti di ingresso/uscita di ogni fermata sono FISSI dentro la passata
        // (anello: entrata calcolata dal tour corrente; path: i due capi, scambiati dal verso) e un
        // candidato costa O(n) senza allocazioni; le entrate degli anelli si ricalcolano solo dopo
        // una mossa accettata. Passate <= 20.
        if (use_tour && tour_out.size() >= 2 && tour_out.size() <= 200) {
            const size_t n = tour_out.size();
            std::vector<Point> loop_in(units.size());
            auto refresh_loop_in = [&](const std::vector<Stop> &t) {
                Point pp = head, e;
                for (const Stop &st : t) {
                    stop_cost(st, pp, e);
                    if (st.u->loop != nullptr) loop_in[size_t(st.u - units.data())] = e;
                    pp = e;
                }
            };
            auto eval_fixed = [&](const std::vector<Stop> &t) -> double {
                Point  pp = head;
                double sum = 0., mx = 0.;
                for (const Stop &st : t) {
                    Point in, out;
                    if (st.u->loop != nullptr) { in = out = loop_in[size_t(st.u - units.data())]; }
                    else { in = st.rev ? st.u->ee->last_point() : st.u->ee->first_point(); out = st.rev ? st.u->ee->first_point() : st.u->ee->last_point(); }
                    const double d = (in - pp).cast<double>().norm();
                    sum += d; mx = std::max(mx, d); pp = out;
                }
                return sum + mx;
            };
            refresh_loop_in(tour_out);
            double cur_cost = eval_fixed(tour_out);
            std::vector<Stop> cand;
            cand.reserve(n);
            bool improved = true;
            // Sforzo limitato sui tour grandi: or-opt e' O(n^3) per passata.
            const int    max_pass = n > 150 ? 2 : (n > 60 ? 6 : 20);
            const size_t max_len  = n > 150 ? 1 : 3;
            for (int pass = 0; improved && pass < max_pass; ++ pass) {
                improved = false;
                // Orientation flips.
                for (size_t i = 0; i < n; ++ i)
                    if (tour_out[i].u->loop == nullptr && ! tour_out[i].u->fixed) {
                        tour_out[i].rev = ! tour_out[i].rev;
                        const double c = eval_fixed(tour_out);
                        if (c < cur_cost - 1.) { cur_cost = c; improved = true; } else tour_out[i].rev = ! tour_out[i].rev;
                    }
                // Or-opt: move a block of 1..3 stops elsewhere, straight or reversed (first improvement).
                for (size_t len = 1; len <= max_len && len < n; ++ len)
                    for (size_t i = 0; i + len <= n; ++ i) {
                        bool done_move = false;
                        for (size_t j = 0; j + len <= n && ! done_move; ++ j) {
                            if (j == i) continue;
                            for (int r = 0; r < 2 && ! done_move; ++ r) {
                                cand.clear();
                                for (size_t k = 0; k < n; ++ k) {
                                    if (k >= i && k < i + len) continue;
                                    if (cand.size() == j) {
                                        for (size_t q = 0; q < len; ++ q) {
                                            Stop st = r == 0 ? tour_out[i + q] : tour_out[i + len - 1 - q];
                                            if (r == 1 && st.u->loop == nullptr && ! st.u->fixed) st.rev = ! st.rev;
                                            cand.push_back(st);
                                        }
                                    }
                                    cand.push_back(tour_out[k]);
                                }
                                if (cand.size() == j)
                                    for (size_t q = 0; q < len; ++ q) {
                                        Stop st = r == 0 ? tour_out[i + q] : tour_out[i + len - 1 - q];
                                        if (r == 1 && st.u->loop == nullptr && ! st.u->fixed) st.rev = ! st.rev;
                                        cand.push_back(st);
                                    }
                                const double c = eval_fixed(cand);
                                if (c < cur_cost - 1.) { tour_out = cand; refresh_loop_in(tour_out); cur_cost = eval_fixed(tour_out); improved = true; done_move = true; }
                            }
                        }
                        if (done_move) break;
                    }
                // 2-opt: reverse a segment (orientations flipped), first improvement per i.
                for (size_t i = 0; i + 1 < n; ++ i)
                    for (size_t j = i + 1; j < n; ++ j) {
                        cand = tour_out;
                        std::reverse(cand.begin() + i, cand.begin() + j + 1);
                        for (size_t k = i; k <= j; ++ k) if (cand[k].u->loop == nullptr && ! cand[k].u->fixed) cand[k].rev = ! cand[k].rev;
                        const double c = eval_fixed(cand);
                        if (c < cur_cost - 1.) { tour_out = cand; refresh_loop_in(tour_out); cur_cost = eval_fixed(tour_out); improved = true; break; }
                    }
            }
        }
        static const bool tour_dbg = SinglePathEnv::get().route_dbg;
        {
            Point  pp = head, e;
            double mx = 0., sum = 0.;
            for (const Stop &st : tour_out) { const double d = stop_cost(st, pp, e); sum += d; mx = std::max(mx, d); pp = e; }
            sum_out = sum; mx_out = mx; end_out = pp;
            if (dbg && tour_dbg) std::fprintf(stderr, "[ROUTE] z=%.1f tour di %zu maggiori su %zu unita': salti %.0f mm, massimo %.0f mm (%s)\n",
                         this->m_layer != nullptr ? this->m_layer->print_z : 0., tour_out.size(), units.size(), sum * SCALING_FACTOR, mx * SCALING_FACTOR,
                         use_tour ? "ottimizzato" : "greedy");
        }
    };
    {
        GCodeSPProfile::Scope sp_prof_scope(GCodeSPProfile::phRoutedDecide);
        // Tour dei soli maggiori dalla testa reale; poi ogni corta fuori reach sceglie fra contatto e fermata.
        const Point       head0 = plan_head != nullptr ? *plan_head : this->last_pos();
        std::vector<Stop> t0;
        double            sum0 = 0., mx0 = 0.;
        Point             end0 = head0;
        build_tour(head0, t0, false, sum0, mx0, end0);
        // Punti di uscita lungo il tour (e_0 = testa) e di entrata di ogni fermata.
        std::vector<Point> exits { head0 }, entries;
        for (const Stop &st : t0) {
            Point e;
            stop_cost(st, exits.back(), e);
            entries.emplace_back(st.u->loop != nullptr ? e : (st.rev ? st.u->ee->last_point() : st.u->ee->first_point()));
            exits.emplace_back(e);
        }
        auto dist = [](const Point &a, const Point &b) { return (a - b).cast<double>().norm(); };
        // Passo 0 (2026-09-08, figure con support, layer 130): anche un MAGGIORE aperto (top
        // monotonico con i capi a piu' di 24 w) puo' costare meno come contatto di un anello
        // sospendibile (d(v,a) + d(v,b): entra da un capo, esce dall'altro, torna) che come fermata
        // del tour (dove l'anello e' una fermata sola: il top attaccato alla lining ma lontano dalla
        // seam costava 419 mm per ultimo). Se vince il contatto perde le proprie sospensioni:
        // e' nel prezzo. Gli anelli lunghi restano fermate.
        {
            bool changed = false;
            for (size_t i = 0; i < units.size(); ++ i) {
                if (! is_major[i] || units[i].loop != nullptr) continue;
                const Unit &U = units[i];
                int    bl = -1;
                double c_abs = std::numeric_limits<double>::max();
                for (size_t j = 0; j < units.size(); ++ j)
                    if (j != i && is_major[j] && units[j].loop != nullptr && suspendable(units[j])) {
                        // il minimo di d(v,a) + d(v,b) non puo' scendere sotto le due distanze
                        // dalla bbox dei campioni: se anche cosi' non batte il record, si salta
                        if (bb_dist(sbb[j], U.ee->first_point()) + bb_dist(sbb[j], U.ee->last_point()) >= c_abs)
                            continue;
                        for (const Point &v : samples[j]) {
                            const double c = dist(v, U.ee->first_point()) + dist(v, U.ee->last_point());
                            if (c < c_abs) { c_abs = c; bl = int(j); }
                        }
                    }
                if (bl < 0) continue;
                // Costo come fermata: la sua posizione attuale nel tour t0 (prev -> in, out -> next, meno prev -> next).
                double c_ins = std::numeric_limits<double>::max();
                for (size_t k = 0; k < t0.size(); ++ k)
                    if (t0[k].u == &units[i]) {
                        const Point &prev = exits[k];
                        const Point  in   = t0[k].rev ? U.ee->last_point() : U.ee->first_point();
                        const Point  out  = t0[k].rev ? U.ee->first_point() : U.ee->last_point();
                        double c = dist(prev, in);
                        if (k + 1 < entries.size()) c += dist(out, entries[k + 1]) - dist(prev, entries[k + 1]);
                        c_ins = c;
                    }
                if (c_abs < c_ins) {
                    assigned[i] = bl;
                    is_major[i] = false;
                    in_tour[i]  = false;
                    changed     = true;
                }
            }
            if (changed) {
                // Tour dei maggiori rimasti, per le decisioni delle corte.
                t0.clear(); exits.assign(1, head0); entries.clear();
                build_tour(head0, t0, false, sum0, mx0, end0);
                for (const Stop &st : t0) {
                    Point e;
                    stop_cost(st, exits.back(), e);
                    entries.emplace_back(st.u->loop != nullptr ? e : (st.rev ? st.u->ee->last_point() : st.u->ee->first_point()));
                    exits.emplace_back(e);
                }
            }
        }
        own_cost.assign(units.size(), std::numeric_limits<double>::max());
        for (size_t i = 0; i < units.size(); ++ i) {
            if (is_major[i] || assigned[i] >= 0) continue;
            const Unit &U = units[i];
            // Costo come contatto del maggiore sospendibile piu' vicino: dal vertice v all'entrata,
            // dall'uscita a v (anello: 2 d).
            int    bl = -1;
            double c_abs = std::numeric_limits<double>::max();
            for (size_t j = 0; j < units.size(); ++ j)
                if (j != i && is_major[j] && suspendable(units[j])) {
                    double best = std::numeric_limits<double>::max();
                    if (U.loop != nullptr) {
                        // 2 x la distanza minima fra i due insiemi di campioni: il doppio ciclo
                        // 512 x 512 diventa una ricerca potata per ogni campione della maggiore.
                        if (2. * bb_gap(sbb[i], sbb[j]) >= c_abs)
                            continue; // non puo' battere il record
                        const std::vector<SPt> &S = sorted_of(i);
                        double   best2 = std::numeric_limits<double>::max();
                        uint32_t bi    = std::numeric_limits<uint32_t>::max();
                        Point    bp;
                        for (const Point &v : samples[j]) {
                            const double lb = bb_dist(sbb[i], v);
                            if (lb * lb >= best2)
                                continue; // da qui nessun campione di i puo' migliorare il minimo
                            nearest_sample(S, v, best2, bi, bp);
                        }
                        // insieme vuoto: la scansione lineare dava 2 x DBL_MAX, cioe' infinito
                        best = best2 == std::numeric_limits<double>::max() ?
                               std::numeric_limits<double>::infinity() : 2. * std::sqrt(best2);
                    } else {
                        if (bb_dist(sbb[j], U.ee->first_point()) + bb_dist(sbb[j], U.ee->last_point()) >= c_abs)
                            continue;
                        for (const Point &v : samples[j])
                            best = std::min(best, dist(v, U.ee->first_point()) + dist(v, U.ee->last_point()));
                    }
                    if (best < c_abs) { c_abs = best; bl = int(j); }
                }
            own_cost[i] = c_abs;
            if (absorb_reach[i]) continue;
            // Costo come fermata: inserimento piu' economico nel tour dei maggiori (ogni posizione,
            // entrambi i versi; dopo l'ultima fermata solo l'andata).
            double c_ins = std::numeric_limits<double>::max();
            for (int r = 0; r < (U.loop != nullptr || U.fixed ? 1 : 2); ++ r)
                for (size_t k = 0; k < exits.size(); ++ k) {
                    Point ue, ux;
                    if (U.loop != nullptr) {
                        double   best2 = std::numeric_limits<double>::max();
                        uint32_t bi    = std::numeric_limits<uint32_t>::max();
                        nearest_sample(sorted_of(i), exits[k], best2, bi, ue);
                        ux = ue;
                    } else {
                        ue = r == 0 ? U.ee->first_point() : U.ee->last_point();
                        ux = r == 0 ? U.ee->last_point()  : U.ee->first_point();
                    }
                    double c = dist(exits[k], ue);
                    if (k < entries.size())
                        c += dist(ux, entries[k]) - dist(exits[k], entries[k]);
                    c_ins = std::min(c_ins, c);
                }
            if (bl >= 0 && c_abs <= c_ins)
                assigned[i] = bl;
            else
                in_tour[i] = true;
        }
        static const bool adbg = SinglePathEnv::get().route_dbg;
        if (adbg && plan_start == nullptr) {
            size_t na = 0, nt = 0, nr = 0;
            for (size_t i = 0; i < units.size(); ++ i) if (! is_major[i]) { if (absorb_reach[i]) ++ nr; else if (assigned[i] >= 0) ++ na; else ++ nt; }
            std::fprintf(stderr, "[ROUTE] z=%.1f corte: %zu entro reach, %zu assegnate per costo, %zu fermate del tour\n",
                         this->m_layer != nullptr ? this->m_layer->print_z : 0., nr, na, nt);
        }
    }
    if (plan_start != nullptr) {
        // Ginger (2026-09-07, figure plate 3, layer 1-3): la seam del muro (hook) si appuntava sull'entrata
        // dell'infill piu' vicina alla testa; da li' il tour delle bande del bottom era costretto a un
        // ritorno da 150-200 mm. Qui si prova ogni capo di ogni fermata del tour come inizio e si
        // sceglie quello con costo minimo = salto testa->inizio (il cambio layer) + salti del tour +
        // salto massimo. La seam del muro va li' (anello chiuso: costo zero).
        const Point head   = *plan_head;
        double      best_c = std::numeric_limits<double>::max();
        Point       best_s = head;
        bool        found  = false;
        std::vector<Stop> best_t;
        const bool  first_layer_plan = this->m_layer != nullptr && this->m_layer->id() == 0;
        // Lookahead: dove puo' cominciare l'infill del layer sopra (capi dei path, campioni degli
        // anelli). La distanza dalla FINE del tour al piu' vicino e' il prossimo cambio layer:
        // senza, il layer N sceglieva un tour che scaricava 186 mm sul cambio verso N+1 (L183/184).
        Points next_pts;
        if (plan_next != nullptr)
            next_pts.emplace_back(*plan_next); // isola successiva nello stesso layer: la partenza va li'
        else if (this->m_layer != nullptr && this->m_layer->upper_layer != nullptr) {
            const PrintRegionConfig *scan_cfg = nullptr;
            std::function<void(const ExtrusionEntity *)> scan = [&](const ExtrusionEntity *e) {
                if (const auto *c = dynamic_cast<const ExtrusionEntityCollection *>(e)) {
                    // A fill collection may be empty (see process_layer): it has no first_point().
                    if (c->entities.empty())
                        return;
                    if (c->no_sort) {
                        next_pts.emplace_back(c->first_point());
                        // A surface_start_at_wall surface is entered only at its first point: its last
                        // point is the island centre.
                        if (! is_surface_from_wall(*c, *scan_cfg, false))
                            next_pts.emplace_back(c->last_point());
                        return;
                    }
                    for (const ExtrusionEntity *ch : c->entities) scan(ch);
                    return;
                }
                if (dynamic_cast<const ExtrusionLoop *>(e) != nullptr) {
                    Points pts;
                    e->collect_points(pts);
                    const size_t stride = std::max<size_t>(1, pts.size() / 64);
                    for (size_t k = 0; k < pts.size(); k += stride) next_pts.emplace_back(pts[k]);
                    return;
                }
                next_pts.emplace_back(e->first_point());
                next_pts.emplace_back(e->last_point());
            };
            for (const LayerRegion *lr : this->m_layer->upper_layer->regions()) {
                scan_cfg = &lr->region().config();
                for (const ExtrusionEntity *e : lr->fills.entities)
                    if (e->role() != erIroning)
                        scan(e);
            }
        }
        auto try_start = [&](const Point &sp) {
            std::vector<Stop> t;
            double sum = 0., mx = 0.;
            Point  end = sp;
            build_tour(sp, t, false, sum, mx, end);
            // Al primo layer il salto testa->inizio viene dallo skirt, sopra il piano vuoto:
            // non e' un cambio layer, non conta.
            // I salti di cambio layer (d0 in arrivo, dnext in partenza) pesano GINGER_SP_CHANGE_W
            // (default 1.5) rispetto ai salti dentro il layer: "il cambio layer e' la cosa piu'
            // delicata".
            static const double change_w2 = SinglePathEnv::get().change_w;
            const double d0 = (first_layer_plan ? 0. : (sp - head).cast<double>().norm()) * change_w2;
            double dnext = 0.;
            if (! next_pts.empty()) {
                dnext = std::numeric_limits<double>::max();
                for (const Point &np : next_pts) dnext = std::min(dnext, (np - end).cast<double>().norm());
                dnext *= change_w2;
            }
            const double c = d0 + sum + dnext + std::max(mx, std::max(d0, dnext));
            if (c < best_c) { best_c = c; best_s = sp; found = true; best_t = t; }
        };
        // Candidati di inizio: solo i K piu' vicini alla testa (GINGER_SP_PLAN_K, default 8; al primo
        // layer 16 perche' l'arrivo dallo skirt non conta). Ogni candidato costa un build_tour: con
        // tutti i capi di tutte le fermate erano 2 n tour per layer.
        Points all_cands;
        if (plan_candidates != nullptr && ! plan_candidates->empty()) {
            // Inizi imposti (ancore rib di questo layer): la seam DEVE stare in un rib, il tour
            // decide in quale.
            all_cands = *plan_candidates;
        } else
        for (size_t i = 0; i < units.size(); ++ i)
            if (in_tour[i]) {
                if (units[i].loop != nullptr) {
                    double bd = std::numeric_limits<double>::max();
                    Point  bp;
                    for (const Point &pt : samples[i]) { const double d = (pt - head).cast<double>().norm(); if (d < bd) { bd = d; bp = pt; } }
                    if (bd < std::numeric_limits<double>::max()) all_cands.emplace_back(bp);
                } else {
                    all_cands.emplace_back(units[i].ee->first_point());
                    if (! units[i].fixed)
                        all_cands.emplace_back(units[i].ee->last_point());
                }
            }
        {
            static const size_t plan_k = [] { const char *v = std::getenv("GINGER_SP_PLAN_K"); return v ? size_t(std::atoi(v)) : size_t(8); }();
            const size_t k = first_layer_plan ? 2 * plan_k : plan_k;
            if (all_cands.size() > k) {
                std::stable_sort(all_cands.begin(), all_cands.end(), [&](const Point &a, const Point &b) {
                    return (a - head).cast<double>().squaredNorm() < (b - head).cast<double>().squaredNorm(); });
                all_cands.resize(k);
            }
        }
        for (const Point &sp : all_cands)
            try_start(sp);
        if (found) {
            *plan_start = best_s;
            s_single_path_planned_tour.start = best_s;
            s_single_path_planned_tour.stops.clear();
            for (const Stop &st : best_t)
                s_single_path_planned_tour.stops.emplace_back(st.u->ee, st.rev);
            s_single_path_planned_tour.valid = true;
            s_single_path_planned_tour.cost  = best_c;
            static const bool pdbg = SinglePathEnv::get().route_dbg;
            if (pdbg)
                std::fprintf(stderr, "[ROUTE] z=%.1f piano seam: inizio (%.1f,%.1f) a %.0f mm dalla testa, costo %.0f mm\n",
                             this->m_layer != nullptr ? this->m_layer->print_z : 0., best_s.x() * SCALING_FACTOR, best_s.y() * SCALING_FACTOR,
                             (best_s - head).cast<double>().norm() * SCALING_FACTOR, best_c * SCALING_FACTOR);
            return std::string("planned");
        }
        return std::string();
    }
    {
        bool reused = false;
        if (s_single_path_planned_tour.valid &&
            (s_single_path_planned_tour.start - this->last_pos()).cast<double>().norm() < scale_(5.)) {
            std::vector<Stop> t;
            for (const auto &ps : s_single_path_planned_tour.stops) {
                Unit *u = nullptr;
                for (Unit &v : units) if (v.ee == ps.first) { u = &v; break; }
                if (u == nullptr) { t.clear(); break; }
                t.push_back({ u, ps.second });
            }
            size_t n_in = 0;
            for (size_t i = 0; i < units.size(); ++ i) if (in_tour[i]) ++ n_in;
            if (! t.empty() && t.size() == n_in) {
                tour   = t;
                reused = true;
                static const bool rdbg = SinglePathEnv::get().route_dbg;
                if (rdbg) {
                    Point pp = this->last_pos(), e; double sum = 0., mx = 0.;
                    for (const Stop &st : tour) { const double d = stop_cost(st, pp, e); sum += d; mx = std::max(mx, d); pp = e; }
                    std::fprintf(stderr, "[ROUTE] z=%.1f tour pianificato riusato: %zu fermate, salti %.0f mm, massimo %.0f mm\n",
                                 this->m_layer != nullptr ? this->m_layer->print_z : 0., tour.size(), sum * SCALING_FACTOR, mx * SCALING_FACTOR);
                }
            }
        }
        s_single_path_planned_tour.valid = false;
        if (! reused) {
            double sum = 0., mx = 0.;
            Point  end;
            build_tour(this->last_pos(), tour, true, sum, mx, end);
        }
    }
    emit_suspended = [&](Unit &un, bool rev, int depth) {
        const Point cur = this->last_pos();
        if (depth >= kMaxDepth) {
            emit_unit(un);
            return;
        }
        static const bool route_dbg = SinglePathEnv::get().route_dbg;
        // Ginger (figure plate 3, layer 1-2: "un travel di 317 mm ai primi layer
        // e' la prima causa di layer shift"): anche un PATH APERTO (la spazzata monotonica del
        // bottom/top, una sola polilinea da metri) si sospende come un anello: entrata dal capo piu'
        // vicino, ai vertici che sfiorano una toppa laterale la si stampa e si riprende dallo stesso
        // vertice. Prima le 24 toppe laterali del layer 2 restavano per la fine, in catena greedy
        // (317 mm, 176 mm al layer 1).
        const ExtrusionPath *open_path = (un.loop == nullptr && ! un.atomic) ? dynamic_cast<const ExtrusionPath *>(un.ee) : nullptr;
        if (open_path == nullptr && (un.loop == nullptr || un.loop->paths.size() != 1)) {
            if (route_dbg && un.loop != nullptr)
                std::fprintf(stderr, "[ROUTE] z=%.1f loop con %zu path (%.0f mm): emesso intero, niente sospensione\n",
                             this->m_layer != nullptr ? this->m_layer->print_z : 0., un.loop->paths.size(), un.loop->length() * SCALING_FACTOR);
            emit_unit(un);
            return;
        }
        // Closed single-path loop or open path: look for suspension opportunities before committing to it.
        un.done = true;
        const ExtrusionPath &proto = open_path != nullptr ? *open_path : un.loop->paths.front();
        // Ginger (figure plate 3, layer 95): a 4 cordoni un pezzetto di sparse
        // a 10 mm dall'anello (accanto a un bridge) non veniva sospeso e restava per ultimo: 298 mm
        // per andarci, layer finito lontano dalla seam e cambio layer che paga il ritorno (67 cambi
        // >= 50 mm, 14 m). Una deviazione di 20 mm andata e ritorno costa un decimo. Sonda
        // GINGER_SP_TOUCH_W=<cordoni> per misurare altri valori.
        // Misurato (plate 3): allargare a 12w anche i salti del CLUSTER peggiora tutto (top in catena
        // 34 -> 234, travel sparse 17.4 -> 20.9 m): il cluster trascina la testa lontano dall'anello.
        // Quindi: touch = 4w per i salti fra unita' del cluster, reach = 12w solo per i CONTATTI di
        // sospensione (deviazione dall'anello e ritorno).
        static const double reach_w = SinglePathEnv::get().touch_w;
        const double         touch = 4. * scale_(double(proto.width));
        const double         reach = reach_w * scale_(double(proto.width));
        // Rotate a copy of the loop so it starts at the point nearest the head (free seam); an open
        // path is entered from its nearer end.
        ExtrusionLoop lp;
        Polyline      open_poly;
        ExtrusionPath open_oriented; // Ginger (2026-10-01): il path intero, cosi' i ritagli portano le larghezze
        if (open_path != nullptr) {
            open_oriented = *open_path;
            if (rev) // orientamento deciso dal tour (non il capo piu' vicino: conta dove si esce)
                open_oriented.reverse();
            open_poly = open_oriented.polyline;
        } else {
            lp = *un.loop;
            lp.split_at(cur, false);
        }
        const Polyline &poly = open_path != nullptr ? open_poly : lp.paths.front().polyline;
        // Contacts: for every unprinted unit, the loop vertex nearest to one of its entries.
        struct Contact { size_t idx; Unit *unit; };
        std::vector<Contact> contacts;
        if (poly.size() >= 3)
            for (Unit &u : units)
                if (! u.done) {
                    // Ginger (2026-09-07, figure plate 3, layer 118): un anello chiuso LUNGO adiacente a un
                    // anellino non e' un "contatto" da stampare intero dentro la sospensione dell'anellino
                    // (2609 mm emessi senza le proprie sospensioni, 90 top raggiungibili lasciati per la
                    // fine del layer su 20 anelli, 6.1 m di travel). Resta al giro principale.
                    if (depth + 1 >= kMaxDepth && long_unit(u, touch) && assigned[size_t(&u - units.data())] != int(&un - units.data()))
                        continue;
                    Points entries;
                    if (u.loop != nullptr) {
                        Points pts;
                        u.ee->collect_points(pts);
                        const size_t stride = std::max<size_t>(1, pts.size() / 64);
                        for (size_t k = 0; k < pts.size(); k += stride)
                            entries.emplace_back(pts[k]);
                    } else {
                        entries.emplace_back(u.ee->first_point());
                        if (! u.fixed)
                            entries.emplace_back(u.ee->last_point());
                    }
                    // Unita' assegnata a questo maggiore: contatto anche oltre reach.
                    double bdist = assigned[size_t(&u - units.data())] == int(&un - units.data()) ? std::numeric_limits<double>::max() : reach;
                    size_t bidx  = std::numeric_limits<size_t>::max();
                    for (size_t i = 0; i < poly.size(); ++ i)
                        for (const Point &e : entries) {
                            const double d = (poly.points[i] - e).cast<double>().norm();
                            if (d < bdist) { bdist = d; bidx = i; }
                        }
                    if (bidx != std::numeric_limits<size_t>::max())
                        contacts.push_back({ bidx, &u });
                }
        if (route_dbg) {
            size_t left = 0;
            for (const Unit &u : units) if (! u.done) ++ left;
            std::fprintf(stderr, "[ROUTE] z=%.1f %s %.0f mm: %zu vertici, %zu contatti, %zu unita restanti, touch=%.1f, capi (%.0f,%.0f)/(%.0f,%.0f)\n",
                         this->m_layer != nullptr ? this->m_layer->print_z : 0., open_path != nullptr ? "path" : "loop",
                         proto.polyline.length() * SCALING_FACTOR, poly.size(), contacts.size(), left, touch * SCALING_FACTOR,
                         poly.first_point().x() * SCALING_FACTOR, poly.first_point().y() * SCALING_FACTOR,
                         poly.last_point().x() * SCALING_FACTOR, poly.last_point().y() * SCALING_FACTOR);
        }
        if (contacts.empty()) {
            // No neighbour to interleave: print the unit whole (identical to the plain path,
            // including seam gap clipping and wipe handling; open paths from the nearer end).
            if (open_path != nullptr) {
                gcode += this->extrude_path(open_oriented, extrusion_name);
            } else
                gcode += this->extrude_entity(*un.ee, extrusion_name);
            return;
        }
        std::sort(contacts.begin(), contacts.end(), [](const Contact &l, const Contact &r) { return l.idx < r.idx; });
        // Ginger (2026-10-09, knee + Bar Stool): nessun arco piu' corto di 1.5 cordoni fra due sospensioni. Un
        // contatto accanto all'inizio dell'anello, alla sua fine o al contatto precedente lasciava un tratto di
        // 0.2-2.5 mm stampato fra due travel (13 mozziconi sul knee, 3 sul Bar Stool piatto 2): lo stesso cordone,
        // isolato solo dall'ordine. Il contatto troppo vicino si aggancia al punto di sospensione precedente (o
        // all'inizio: l'unita' si stampa prima e l'anello parte intero); la coda corta dopo l'ultima sospensione
        // si stampa prima di essa, e la sospensione passa alla fine dell'anello. Stessa geometria, altro ordine.
        // "Corto" con lo stesso metro di Fill::drop_stray_fragments, l'INGOMBRO (lato massimo del riquadro sotto
        // 1.5 cordoni), non la lunghezza: un arco a V da 3.6 mm in un riquadro di 1.9 x 2.3 e' un mozzicone uguale
        // (verifica 2026-10-09: 11 archi cosi' sopravvivevano al metro della lunghezza).
        {
            const double min_arc = 1.5 * scale_(double(proto.width));
            // min/max a mano: BoundingBox(p, p) nasce NON definito e il primo merge() scarta p (un arco di un solo
            // segmento dritto misurava 0 e veniva agganciato anche lungo 15 mm - verifica 2026-10-09)
            auto small_arc = [&poly, min_arc](size_t i_from, size_t i_to) {
                Point lo = poly.points[i_from], hi = lo;
                for (size_t i = i_from + 1; i <= i_to; ++ i) {
                    lo = lo.cwiseMin(poly.points[i]);
                    hi = hi.cwiseMax(poly.points[i]);
                    if (double(std::max(hi.x() - lo.x(), hi.y() - lo.y())) >= min_arc)
                        return false;
                }
                return true;
            };
            size_t anchor = 0;
            for (Contact &c : contacts) {
                if (small_arc(anchor, c.idx))
                    c.idx = anchor;
                else
                    anchor = c.idx;
            }
            if (anchor != 0 && small_arc(anchor, poly.size() - 1))
                for (Contact &c : contacts)
                    if (c.idx == anchor)
                        c.idx = poly.size() - 1;
        }
        // Walk the loop as arcs, suspending at each contact; the final arc carries the seam gap.
        auto emit_arc = [&](size_t i_from, size_t i_to, bool clip_tail) {
            if (i_to <= i_from)
                return;
            // Ginger (2026-10-01): il tratto fra due sospensioni, con le sue larghezze per segmento.
            const ExtrusionPath &arc_src = open_path != nullptr ? open_oriented : lp.paths.front();
            ExtrusionPath arc = arc_src.sub_path(i_from, i_to);
            if (clip_tail && open_path == nullptr && m_enable_loop_clipping) {
                const double seam_gap = scale_(m_config.seam_gap.get_abs_value(EXTRUDER_CONFIG(nozzle_diameter)));
                if (arc.polyline.length() > 2. * seam_gap)
                    arc.clip_end(seam_gap);
            }
            if (arc.polyline.size() >= 2)
                gcode += this->extrude_path(arc, extrusion_name);
        };
        size_t seg_start = 0;
        for (const Contact &c : contacts) {
            if (c.unit->done)
                continue; // consumed by an earlier cluster
            if (c.idx > seg_start)
                emit_arc(seg_start, c.idx, c.idx == poly.size() - 1); // all'ultimo vertice l'arco chiude l'anello: porta la cucitura
            seg_start = c.idx; // the loop resumes right where it was suspended
            emit_suspended(*c.unit, nearer_from_end(*c.unit), depth + 1);
            const Point anchor_pt = poly.points[c.idx];
            route_cluster(touch, depth + 1, &anchor_pt);
        }
        emit_arc(seg_start, poly.size() - 1, true);
    };
    size_t ti = 0;
    for (;;) {
        while (ti < tour.size() && tour[ti].u->done)
            ++ ti;
        const Point cur = this->last_pos();
        // Corte (non maggiori): greedy come prima, ma solo se piu' vicine della prossima maggiore
        // del tour.
        Unit  *sh = nullptr;
        double ds = std::numeric_limits<double>::max();
        for (size_t i = 0; i < units.size(); ++ i)
            if (! units[i].done && ! in_tour[i]) {
                const double d = entry_cost(units[i], cur);
                if (d < ds && ! absorb_reach[i] && assigned[i] < 0) { ds = d; sh = &units[i]; }
            }
        double dm = std::numeric_limits<double>::max();
        if (ti < tour.size()) { Point e; dm = stop_cost(tour[ti], cur, e); }
        if (sh == nullptr && ti >= tour.size()) {
            // Restano solo corte assorbibili da nessuno (maggiori finite): greedy.
            for (size_t i = 0; i < units.size(); ++ i)
                if (! units[i].done) {
                    const double d = entry_cost(units[i], cur);
                    if (d < ds) { ds = d; sh = &units[i]; }
                }
            if (sh == nullptr)
                break;
        }
        if (sh != nullptr && ds < dm) {
            emit_unit(*sh);
            continue;
        }
        const Stop stop = tour[ti ++];
        emit_suspended(*stop.u, stop.rev, 0);
    }
    return gcode;
}

// Chain the paths hierarchically by a greedy algorithm to minimize a travel distance.
std::string GCode::extrude_infill(const Print &print, const std::vector<ObjectByExtruder::Island::Region> &by_region, bool ironing)
{
    std::string 		 gcode;
    ExtrusionEntitiesPtr extrusions;
    const char*          extrusion_name = ironing ? "ironing" : "infill";
    for (const ObjectByExtruder::Island::Region &region : by_region)
        if (! region.infills.empty()) {
            extrusions.clear();
            extrusions.reserve(region.infills.size());
            for (ExtrusionEntity *ee : region.infills)
                if ((ee->role() == erIroning) == ironing)
                    extrusions.emplace_back(ee);
            if (! extrusions.empty()) {
                m_config.apply(print.get_print_region(&region - &by_region.front()).config());
                // Ginger Parameter Sweep: keep swept region-level keys (wipe_speed) active.
                if (! m_sweep_gcode_overrides.keys().empty())
                    m_config.apply(m_sweep_gcode_overrides);
                if (m_config.route_infill && ! ironing) {
                    // Ginger single-path: spatial routing with loop suspension replaces the
                    // per-collection chaining (which printed feature-grouped blocks and then
                    // travelled back across the island for pockets the sparse loop had touched).
                    gcode += this->extrude_infill_routed(extrusions, extrusion_name);
                    continue;
                }
                chain_and_reorder_extrusion_entities(extrusions, &m_last_pos);
                for (const ExtrusionEntity *fill : extrusions) {
                    auto *eec = dynamic_cast<const ExtrusionEntityCollection*>(fill);
                    // Ginger surface_start_at_wall: a round spiral surface is turned so that it starts
                    // where the wall ended (see SpiralTurn).
                    std::unique_ptr<ExtrusionEntityCollection> spiral_turned;
                    if (eec != nullptr && is_spiral_surface(*eec, m_config)) {
                        const SpiralTurn turn(*eec, region.perimeters);
                        const double     angle = turn.angle_to(eec->entities.front()->first_point(), m_last_pos);
                        if (turn.valid(angle)) {
                            spiral_turned = turn.turned(*eec, angle);
                            eec           = spiral_turned.get();
                        }
                    }
                    if (eec) {
                        for (ExtrusionEntity *ee : eec->chained_path_from(m_last_pos).entities)
                            gcode += this->extrude_entity(*ee, extrusion_name);
                    } else
                        gcode += this->extrude_entity(*fill, extrusion_name);
                }
            }
        }
    return gcode;
}

std::string GCode::extrude_support(const ExtrusionEntityCollection &support_fills, const ExtrusionRole support_extrusion_role)
{
    GCodeSPProfile::Scope sp_prof_scope(GCodeSPProfile::phSupport);
    static constexpr const char *support_label            = "support material";
    static constexpr const char *support_interface_label  = "support material interface";
    static constexpr const char* support_transition_label = "support transition";
    static constexpr const char* support_ironing_label    = "support ironing";

    std::string gcode;
    if (! support_fills.entities.empty()) {

        ExtrusionEntitiesPtr extrusions;
        extrusions.reserve(support_fills.entities.size());
        for (ExtrusionEntity* ee : support_fills.entities) {
            const auto role = ee->role();
            if ((role == support_extrusion_role) || (support_extrusion_role == erMixed && role != erIroning)) {
                extrusions.emplace_back(ee);
            }
        }
        if (extrusions.empty())
            return gcode;

        chain_and_reorder_extrusion_entities(extrusions, &m_last_pos);

        const double  support_speed            = m_config.support_speed.value;
        const double  support_interface_speed  = m_config.get_abs_value("support_interface_speed");
        for (const ExtrusionEntity *ee : extrusions) {
            ExtrusionRole role = ee->role();
            assert(role == erSupportMaterial || role == erSupportMaterialInterface || role == erSupportTransition || role == erIroning);
            const char* label = (role == erSupportMaterial) ? support_label :
                ((role == erSupportMaterialInterface) ? support_interface_label : 
                ((role == erIroning) ? support_ironing_label : support_transition_label));
            // BBS
            //const double speed = (role == erSupportMaterial) ? support_speed : support_interface_speed;
            const double speed = -1.0;
            const ExtrusionPath* path = dynamic_cast<const ExtrusionPath*>(ee);
            const ExtrusionMultiPath* multipath = dynamic_cast<const ExtrusionMultiPath*>(ee);
            const ExtrusionLoop* loop = dynamic_cast<const ExtrusionLoop*>(ee);
            const ExtrusionEntityCollection* collection = dynamic_cast<const ExtrusionEntityCollection*>(ee);
            if (path)
                gcode += this->extrude_path(*path, label, speed);
            else if (multipath) {
                gcode += this->extrude_multi_path(*multipath, label, speed);
            }
            else if (loop) {
                gcode += this->extrude_loop(*loop, label, speed);
            }
            else if (collection) {
                gcode += extrude_support(*collection, support_extrusion_role);
            }
            else {
                throw Slic3r::InvalidArgument("Unknown extrusion type");
            }
        }
    }
    return gcode;
}

// Ginger: stampa una lista di entita' di support (catena greedy da `from` se dato), con ruolo e
// velocita' del support (decisi da _extrude sul ruolo dell'entita').
std::string GCode::extrude_support_entities(const ExtrusionEntitiesPtr &ents_in, const Point *from)
{
    std::string gcode;
    ExtrusionEntitiesPtr ents(ents_in);
    Point start = from != nullptr ? *from : this->last_pos();
    chain_and_reorder_extrusion_entities(ents, &start);
    // Un path di support che e' un anello aperto solo dal clip (capi entro mezzo cordone) si riapre
    // nel vertice piu' vicino alla testa, con lo stesso spazio di chiusura. Serve al ramo di tree a
    // doppia parete (collezione no_sort: parete interna con l'aggancio, poi l'anello esterno): Orca
    // apre l'anello esterno sul primo vertice del contorno, in un punto qualsiasi del cerchio, e il
    // salto dalla fine della parete interna era di circa un diametro invece di un cordone.
    auto reopened = [this](const ExtrusionPath &p) -> std::unique_ptr<ExtrusionPath> {
        const Points &pts = p.polyline.points;
        if (pts.size() < 4 || ! p.widths.empty())
            return nullptr;
        const double gap = (pts.front() - pts.back()).cast<double>().norm();
        if (gap > 0.5 * scale_(double(p.width)))
            return nullptr;
        const Point cur  = this->last_pos();
        int         best = 0;
        double      bd   = std::numeric_limits<double>::max();
        for (int k = 0; k < int(pts.size()); ++ k)
            if (const double d = (pts[k] - cur).cast<double>().squaredNorm(); d < bd) { bd = d; best = k; }
        if (best == 0 || best == int(pts.size()) - 1)
            return nullptr;
        auto out      = std::make_unique<ExtrusionPath>(p);
        out->polyline = Polygon(pts).split_at_index(best);
        out->polyline.clip_end(gap);
        return out;
    };
    for (const ExtrusionEntity *ee : ents) {
        const auto *coll = dynamic_cast<const ExtrusionEntityCollection *>(ee);
        if (coll != nullptr && coll->no_sort) {
            // ordine salvato, come lo ha costruito il generatore del support
            for (const ExtrusionEntity *ch : coll->entities) {
                if (ch->role() == erIroning)
                    continue; // l'ironing del support si stampa a fine layer
                if (const auto *cc = dynamic_cast<const ExtrusionEntityCollection *>(ch))
                    gcode += this->extrude_support(*cc, m_sp_support_role);
                else if (const auto *p = dynamic_cast<const ExtrusionPath *>(ch); p != nullptr && ! p->is_force_no_extrusion()) {
                    const std::unique_ptr<ExtrusionPath> r = reopened(*p);
                    gcode += this->extrude_entity(r ? *r : *p, "support material", -1.);
                } else
                    gcode += this->extrude_entity(*ch, "support material", -1.);
            }
        } else if (coll != nullptr)
            gcode += this->extrude_support(*coll, m_sp_support_role);
        else
            gcode += this->extrude_entity(*ee, "support material", -1.);
    }
    return gcode;
}

bool GCode::GCodeOutputStream::is_error() const
{
    return ::ferror(this->f);
}

void GCode::GCodeOutputStream::flush()
{
    ::fflush(this->f);
}

void GCode::GCodeOutputStream::close()
{
    if (this->f) {
        ::fclose(this->f);
        this->f = nullptr;
    }
}

void GCode::GCodeOutputStream::write(const char *what)
{
    if (what != nullptr) {
        const char* gcode = what;
        // writes string to file
        fwrite(gcode, 1, ::strlen(gcode), this->f);
        //FIXME don't allocate a string, maybe process a batch of lines?
        m_processor.process_buffer(std::string(gcode));
    }
}

void GCode::GCodeOutputStream::writeln(const std::string &what)
{
    if (! what.empty())
        this->write(what.back() == '\n' ? what : what + '\n');
}

void GCode::GCodeOutputStream::write_format(const char* format, ...)
{
    va_list args;
    va_start(args, format);

    int buflen;
    {
        va_list args2;
        va_copy(args2, args);
        buflen =
    #ifdef _MSC_VER
            ::_vscprintf(format, args2)
    #else
            ::vsnprintf(nullptr, 0, format, args2)
    #endif
            + 1;
        va_end(args2);
    }

    char buffer[1024];
    bool buffer_dynamic = buflen > 1024;
    char *bufptr = buffer_dynamic ? (char*)malloc(buflen) : buffer;
    int res = ::vsnprintf(bufptr, buflen, format, args);
    if (res > 0)
        this->write(bufptr);

    if (buffer_dynamic)
        free(bufptr);

    va_end(args);
}

bool GCode::_needSAFC(const ExtrusionPath &path)
{
    if (!m_small_area_infill_flow_compensator || !m_config.small_area_infill_flow_compensation.value)
        return false;

    static const InfillPattern supported_patterns[] = {
        InfillPattern::ipRectilinear,
        InfillPattern::ipAlignedRectilinear,
        InfillPattern::ipMonotonic,
        InfillPattern::ipMonotonicLine,
    };

    return std::any_of(std::begin(supported_patterns), std::end(supported_patterns), [&](const InfillPattern pattern) {
        return this->on_first_layer() && this->config().bottom_surface_pattern == pattern ||
               path.role() == erSolidInfill && this->config().internal_solid_infill_pattern == pattern ||
               path.role() == erTopSolidInfill && this->config().top_surface_pattern == pattern;
    });
}

std::string GCode::_extrude(const ExtrusionPath &path, std::string description, double speed)
{
    std::string gcode;

    if (is_bridge(path.role()))
        description += " (bridge)";

    const ExtrusionPathSloped* sloped = dynamic_cast<const ExtrusionPathSloped*>(&path);

    const auto get_sloped_z = [&sloped, this](double z_ratio) {
        const auto height = sloped->height;
        return lerp(m_nominal_z - height, m_nominal_z, z_ratio);
    };

    bool slope_need_z_travel = false;
    if (sloped != nullptr && !sloped->is_flat()) {
        auto target_z = get_sloped_z(sloped->slope_begin.z_ratio);
        slope_need_z_travel = m_writer.will_move_z(target_z);
    }
    // Move to first point of extrusion path
    // path is 2D. But in slope lift case, lift z is done in travel_to function.
    // Add m_need_change_layer_lift_z when change_layer in case of no lift if m_last_pos is equal to path.first_point() by chance
    if (!m_last_pos_defined || m_last_pos != path.first_point() || m_need_change_layer_lift_z || slope_need_z_travel) {
        const bool _last_pos_undefined = !m_last_pos_defined;
        gcode += this->travel_to(
            path.first_point(),
            path.role(),
            "move to first " + description + " point",
            sloped == nullptr ? DBL_MAX : get_sloped_z(sloped->slope_begin.z_ratio)
        );
        m_need_change_layer_lift_z = false;
        // Orca: force restore Z after unknown last pos
        if (_last_pos_undefined && !slope_need_z_travel) {
            gcode += this->writer().travel_to_z(m_last_layer_z, "force restore Z after unknown last pos", true);
        }
    }


    // if needed, write the gcode_label_objects_end then gcode_label_objects_start
    // should be already done by travel_to, but just in case
    m_writer.add_object_change_labels(gcode);

    // compensate retraction
    gcode += this->unretract();

    // Orca: optimize for Klipper, set acceleration and jerk in one command
    unsigned int acceleration_i = 0;
    double jerk = 0;
    // adjust acceleration
    if (m_config.default_acceleration.value > 0) {
        double acceleration;
        if (this->on_first_layer() && m_config.initial_layer_acceleration.value > 0) {
            acceleration = m_config.initial_layer_acceleration.value;
#if 0
        } else if (this->object_layer_over_raft() && m_config.first_layer_acceleration_over_raft.value > 0) {
            acceleration = m_config.first_layer_acceleration_over_raft.value;
#endif
        } else if (m_config.get_abs_value("bridge_acceleration") > 0 && is_bridge(path.role())) {
            acceleration = m_config.get_abs_value("bridge_acceleration");
        } else if (m_config.get_abs_value("sparse_infill_acceleration") > 0 && (path.role() == erInternalInfill)) {
            acceleration = m_config.get_abs_value("sparse_infill_acceleration");
        } else if (m_config.get_abs_value("internal_solid_infill_acceleration") > 0 && (path.role() == erSolidInfill)) {
            acceleration = m_config.get_abs_value("internal_solid_infill_acceleration");
        } else if (m_config.outer_wall_acceleration.value > 0 && is_external_perimeter(path.role())) {
            acceleration = m_config.outer_wall_acceleration.value;
        } else if (m_config.inner_wall_acceleration.value > 0 && is_internal_perimeter(path.role())) {
            acceleration = m_config.inner_wall_acceleration.value;
        } else if (m_config.top_surface_acceleration.value > 0 && is_top_surface(path.role())) {
            acceleration = m_config.top_surface_acceleration.value;
        } else {
            acceleration = m_config.default_acceleration.value;
        }
        acceleration_i = (unsigned int)floor(acceleration + 0.5);
    }

    // adjust X Y jerk
    if (m_config.default_jerk.value > 0) {
        if (this->on_first_layer() && m_config.initial_layer_jerk.value > 0) {
            jerk = m_config.initial_layer_jerk.value;
        } else if (m_config.outer_wall_jerk.value > 0 && is_external_perimeter(path.role())) {
             jerk = m_config.outer_wall_jerk.value;
        } else if (m_config.inner_wall_jerk.value > 0 && is_internal_perimeter(path.role())) {
            jerk = m_config.inner_wall_jerk.value;
        } else if (m_config.top_surface_jerk.value > 0 && is_top_surface(path.role())) {
            jerk = m_config.top_surface_jerk.value;
        } else if (m_config.infill_jerk.value > 0 && is_infill(path.role())) {
            jerk = m_config.infill_jerk.value;
        }
        else {
            jerk = m_config.default_jerk.value;
        }
    }

    if (m_writer.get_gcode_flavor() == gcfKlipper) {
        gcode += m_writer.set_accel_and_jerk(acceleration_i, jerk);

    } else {
        gcode += m_writer.set_print_acceleration(acceleration_i);
        gcode += m_writer.set_jerk_xy(jerk);
    }

    // calculate effective extrusion length per distance unit (e_per_mm)
    double filament_flow_ratio = m_config.option<ConfigOptionFloats>("filament_flow_ratio")->get_at(0);
    // We set _mm3_per_mm to effectove flow = Geometric volume * print flow ratio * filament flow ratio * role-based-flow-ratios
    auto _mm3_per_mm = path.mm3_per_mm * this->config().print_flow_ratio;
    _mm3_per_mm *= filament_flow_ratio;
    if (path.role() == erTopSolidInfill)
        _mm3_per_mm *= m_config.top_solid_infill_flow_ratio;
    else if (path.role() == erBottomSurface)
        _mm3_per_mm *= m_config.bottom_solid_infill_flow_ratio;
    else if (path.role() == erInternalBridgeInfill)
        _mm3_per_mm *= m_config.internal_bridge_flow;
    else if(sloped)
        _mm3_per_mm *= m_config.scarf_joint_flow_ratio;
    // Effective extrusion length per distance unit = (filament_flow_ratio/cross_section) * mm3_per_mm / print flow ratio
    // m_writer.extruder()->e_per_mm3() below is (filament flow ratio / cross-sectional area)
    double e_per_mm = m_writer.extruder()->e_per_mm3() * _mm3_per_mm;
    e_per_mm /= filament_flow_ratio;
    // Ginger (2026-10-01): cordone Arachne in UN path con larghezza per segmento (ExtrusionPath::widths).
    // e_per_mm resta quello NOMINALE; ogni segmento lo scala con il suo mm3/mm (vw_factor). La velocita' e'
    // una sola per tutto il cordone, ma il limite di portata del filamento si calcola sul segmento piu'
    // largo, altrimenti nei tratti larghi la portata lo supererebbe. Per l'anteprima ;WIDTH ai cambi.
    const bool   vw_path = path.has_variable_width() && path.mm3_per_mm > 0.;
    // Rete di sicurezza: larghezze presenti ma disallineate dai vertici = qualcuno ha modificato la
    // polilinea senza portarsele dietro. Il cordone esce alla larghezza nominale (mai fuori dal cordone),
    // ma va segnalato: e' il bug che questa struttura deve evitare. GINGER_VW_DEBUG=1: una riga per caso.
    if (! path.widths.empty() && ! path.has_variable_width()) {
        static std::atomic<int> vw_broken { 0 };
        if (vw_broken ++ < 3)
            BOOST_LOG_TRIVIAL(warning) << "Variable-width path with " << path.widths.size() << " widths for "
                                       << path.polyline.points.size() << " points (" << description << "): printed at nominal width";
        if (::getenv("GINGER_VW_DEBUG") != nullptr)
            std::fprintf(stderr, "[VWBROKEN] z=%.2f %s widths=%zu punti=%zu\n", m_layer ? m_layer->print_z : -1.,
                         description.c_str(), path.widths.size(), path.polyline.points.size());
    }
    auto vw_factor = [&path, vw_path](size_t seg) -> double {
        return vw_path ? path.segment_mm3_per_mm(seg) / path.mm3_per_mm : 1.;
    };
    const double _mm3_per_mm_cap = vw_path ? _mm3_per_mm * (path.max_mm3_per_mm() / path.mm3_per_mm) : _mm3_per_mm;
    auto vw_width_tag = [this, &path, vw_path](size_t seg) -> std::string {
        if (! vw_path)
            return std::string();
        const float w = path.segment_width(seg);
        if (std::abs(w - m_last_width) <= 0.001f)
            return std::string();
        m_last_width = w;
        char tag[64];
        sprintf(tag, ";%s%g\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Width).c_str(), w);
        return std::string(tag);
    };



    // set speed
    if (speed == -1) {
        if (path.role() == erPerimeter) {
            speed = m_config.get_abs_value("inner_wall_speed");
            if (sloped) {
                speed = std::min(speed, m_config.scarf_joint_speed.get_abs_value(m_config.get_abs_value("inner_wall_speed")));
            }
        } else if (path.role() == erExternalPerimeter) {
            speed = m_config.get_abs_value("outer_wall_speed");
            if (sloped) {
                speed = std::min(speed, m_config.scarf_joint_speed.get_abs_value(m_config.get_abs_value("outer_wall_speed")));
            }
        } 
        else if(path.role() == erInternalBridgeInfill) {
            speed = m_config.get_abs_value("internal_bridge_speed");
        } else if (path.role() == erOverhangPerimeter || path.role() == erSupportTransition || path.role() == erBridgeInfill) {
            speed = m_config.get_abs_value("bridge_speed");
        } else if (path.role() == erInternalInfill) {
            speed = m_config.get_abs_value("sparse_infill_speed");
        } else if (path.role() == erSolidInfill) {
            speed = m_config.get_abs_value("internal_solid_infill_speed");
        } else if (path.role() == erTopSolidInfill) {
            speed = m_config.get_abs_value("top_surface_speed");
        } else if (path.role() == erIroning) {
            speed = m_config.get_abs_value("ironing_speed");
        } else if (path.role() == erBottomSurface) {
            speed = m_config.get_abs_value("initial_layer_infill_speed");
        } else if (path.role() == erGapFill) {
            speed = m_config.get_abs_value("gap_infill_speed");
        }
        else if (path.role() == erSupportMaterial ||
                 path.role() == erSupportMaterialInterface) {
            const double  support_speed = m_config.support_speed.value;
            const double  support_interface_speed = m_config.get_abs_value("support_interface_speed");
            speed = (path.role() == erSupportMaterial) ? support_speed : support_interface_speed;
        } else {
            throw Slic3r::InvalidArgument("Invalid speed");
        }
    }
    //BBS: if not set the speed, then use the filament_max_volumetric_speed directly
    if (speed == 0)
        speed = EXTRUDER_CONFIG(filament_max_volumetric_speed) / _mm3_per_mm_cap;
    if (this->on_first_layer()) {
        //BBS: for solid infill of initial layer, speed can be higher as long as
        //wall lines have be attached
        if (path.role() != erBottomSurface)
            speed = m_config.get_abs_value("initial_layer_speed");
    }
    else if(m_config.slow_down_layers > 1){
        const auto _layer = layer_id();
        if (_layer > 0 && _layer < m_config.slow_down_layers) {
            const auto first_layer_speed =
                is_perimeter(path.role())
                    ? m_config.get_abs_value("initial_layer_speed")
                    : m_config.get_abs_value("initial_layer_infill_speed");
            if (first_layer_speed < speed) {
                speed = std::min(
                    speed,
                    Slic3r::lerp(first_layer_speed, speed,
                                 (double)_layer / m_config.slow_down_layers));
            }
        }
    }
    // Override skirt speed if set
    if (path.role() == erSkirt) {
        const double skirt_speed = m_config.get_abs_value("skirt_speed");
        if (skirt_speed > 0.0)
        speed = skirt_speed;
    }
    //BBS: remove this config
    //else if (this->object_layer_over_raft())
    //    speed = m_config.get_abs_value("first_layer_speed_over_raft", speed);
    //if (m_config.max_volumetric_speed.value > 0) {
    //    // cap speed with max_volumetric_speed anyway (even if user is not using autospeed)
    //    speed = std::min(
    //        speed,
    //        m_config.max_volumetric_speed.value / _mm3_per_mm
    //    );
    //}
    if (EXTRUDER_CONFIG(filament_max_volumetric_speed) > 0) {
        // cap speed with max_volumetric_speed anyway (even if user is not using autospeed)
        speed = std::min(speed, EXTRUDER_CONFIG(filament_max_volumetric_speed) / _mm3_per_mm_cap);
    }
    // ORCA: resonance‑avoidance on short external perimeters
{
    double ref_speed = speed;  // stash the pre‑cap speed
    if (path.role() == erExternalPerimeter
        && m_config.resonance_avoidance.value) {

        // if our original speed was above “max”, disable RA for this loop
        if (ref_speed > m_config.max_resonance_avoidance_speed.value) {
            m_resonance_avoidance = false;
        }

        // re‑apply volumetric cap
        if (EXTRUDER_CONFIG(filament_max_volumetric_speed) > 0) {
            speed = std::min(
                speed,
                EXTRUDER_CONFIG(filament_max_volumetric_speed) / _mm3_per_mm_cap
            );
        }

        // if still in avoidance mode and under “max”, clamp to “min”
        if (m_resonance_avoidance
            && speed <= m_config.max_resonance_avoidance_speed.value) {
            speed = std::min(speed, m_config.min_resonance_avoidance_speed.value);
        }

        // reset flag for next segment
        m_resonance_avoidance = true;
    }
}
    
    bool variable_speed = false;
    std::vector<ProcessedPoint> new_points {};

    if (m_config.enable_overhang_speed && !this->on_first_layer() &&
        (is_bridge(path.role()) || is_perimeter(path.role()))) {
            bool is_external = is_external_perimeter(path.role());
            double ref_speed   = is_external ? m_config.get_abs_value("outer_wall_speed") : m_config.get_abs_value("inner_wall_speed");
            if (ref_speed == 0)
                ref_speed = EXTRUDER_CONFIG(filament_max_volumetric_speed) / _mm3_per_mm_cap;

            if (EXTRUDER_CONFIG(filament_max_volumetric_speed) > 0) {
                ref_speed = std::min(ref_speed, EXTRUDER_CONFIG(filament_max_volumetric_speed) / _mm3_per_mm_cap);
            }
            if (sloped) {
                ref_speed = std::min(ref_speed, m_config.scarf_joint_speed.get_abs_value(ref_speed));
            }
            
            ConfigOptionPercents         overhang_overlap_levels({90, 75, 50, 25, 13, 0});
            // Ginger: walls measured against what the layer below printed, bridges against its outline
            const bool use_wall_support = is_perimeter(path.role()) && m_config.overhang_measured_on.value != omoOutline;

            if (m_config.slowdown_for_curled_perimeters){
                ConfigOptionFloatsOrPercents dynamic_overhang_speeds(
                    {FloatOrPercent{100, true},
                     (m_config.get_abs_value("overhang_1_4_speed", ref_speed) < 0.5) ?
                         FloatOrPercent{100, true} :
                         FloatOrPercent{m_config.get_abs_value("overhang_1_4_speed", ref_speed) * 100 / ref_speed, true},
                     (m_config.get_abs_value("overhang_2_4_speed", ref_speed) < 0.5) ?
                         FloatOrPercent{100, true} :
                         FloatOrPercent{m_config.get_abs_value("overhang_2_4_speed", ref_speed) * 100 / ref_speed, true},
                     (m_config.get_abs_value("overhang_3_4_speed", ref_speed) < 0.5) ?
                         FloatOrPercent{100, true} :
                         FloatOrPercent{m_config.get_abs_value("overhang_3_4_speed", ref_speed) * 100 / ref_speed, true},
                     (m_config.get_abs_value("overhang_4_4_speed", ref_speed) < 0.5) ?
                         FloatOrPercent{100, true} :
                         FloatOrPercent{m_config.get_abs_value("overhang_4_4_speed", ref_speed) * 100 / ref_speed, true},
                     (m_config.get_abs_value("overhang_4_4_speed", ref_speed) < 0.5) ?
                         FloatOrPercent{100, true} :
                         FloatOrPercent{m_config.get_abs_value("overhang_4_4_speed", ref_speed) * 100 / ref_speed, true}});

                new_points = m_extrusion_quality_estimator.estimate_extrusion_quality(path, overhang_overlap_levels, dynamic_overhang_speeds,
                                                                              ref_speed, speed, m_config.slowdown_for_curled_perimeters, use_wall_support);
        	}else{
                ConfigOptionFloatsOrPercents dynamic_overhang_speeds(
                                                                     {FloatOrPercent{100, true},
                     (m_config.get_abs_value("overhang_1_4_speed", ref_speed) < 0.5) ?
                         FloatOrPercent{100, true} :
                         FloatOrPercent{m_config.get_abs_value("overhang_1_4_speed", ref_speed) * 100 / ref_speed, true},
                     (m_config.get_abs_value("overhang_2_4_speed", ref_speed) < 0.5) ?
                         FloatOrPercent{100, true} :
                         FloatOrPercent{m_config.get_abs_value("overhang_2_4_speed", ref_speed) * 100 / ref_speed, true},
                     (m_config.get_abs_value("overhang_3_4_speed", ref_speed) < 0.5) ?
                         FloatOrPercent{100, true} :
                         FloatOrPercent{m_config.get_abs_value("overhang_3_4_speed", ref_speed) * 100 / ref_speed, true},
                      (m_config.get_abs_value("overhang_4_4_speed", ref_speed) < 0.5) ?
                            FloatOrPercent{100, true} :
                            FloatOrPercent{m_config.get_abs_value("overhang_4_4_speed", ref_speed) * 100 / ref_speed, true},
                     FloatOrPercent{m_config.get_abs_value("bridge_speed") * 100 / ref_speed, true}});

                new_points = m_extrusion_quality_estimator.estimate_extrusion_quality(path, overhang_overlap_levels, dynamic_overhang_speeds,
                                                                              ref_speed, speed, m_config.slowdown_for_curled_perimeters, use_wall_support);
            }
            variable_speed = std::any_of(new_points.begin(), new_points.end(),
                                         [speed](const ProcessedPoint &p) { return fabs(double(p.speed) - speed) > 1; }); // Ignore small speed variations (under 1mm/sec)
    }

    double F = speed * 60;  // convert mm/sec to mm/min
    
    // Orca: Dynamic PA
    // If adaptive PA is enabled, by default evaluate PA on all extrusion moves
    bool evaluate_adaptive_pa = false;
    bool role_change = (m_last_extrusion_role != path.role());
    if (EXTRUDER_CONFIG(adaptive_pressure_advance) && EXTRUDER_CONFIG(enable_pressure_advance)) {
        evaluate_adaptive_pa = true;
        // If we have already emmited a PA change because the m_multi_flow_segment_path_pa_set is set
        // skip re-issuing the PA change tag.
        if (m_multi_flow_segment_path_pa_set && evaluate_adaptive_pa)
            evaluate_adaptive_pa = false;
        // TODO: Explore forcing evaluation of PA if a role change is happening mid extrusion.
        // TODO: This would enable adapting PA for overhang perimeters as they are part of the current loop
        // TODO: The issue with simply enabling PA evaluation on a role change is that the speed change
        // TODO: is issued before the overhang perimeter role change is triggered
        // TODO: because for some reason (maybe path segmentation upstream?) there is a short path extruded
        // TODO: with the overhang speed and flow before the role change is flagged in the path.role() function.
        if(role_change)
            evaluate_adaptive_pa = true;
    }
    // Orca: End of dynamic PA trigger flag segment
    
    //Orca: process custom gcode for extrusion role change
    if (path.role() != m_last_extrusion_role && !m_config.change_extrusion_role_gcode.value.empty()) {
            DynamicConfig config;
            config.set_key_value("extrusion_role", new ConfigOptionString(extrusion_role_to_string_for_parser(path.role())));
            config.set_key_value("last_extrusion_role", new ConfigOptionString(extrusion_role_to_string_for_parser(m_last_extrusion_role)));
            config.set_key_value("layer_num", new ConfigOptionInt(m_layer_index + 1));
            config.set_key_value("layer_z", new ConfigOptionFloat(m_layer == nullptr ? m_last_height : m_layer->print_z));
            gcode += this->placeholder_parser_process("change_extrusion_role_gcode",
                                                      m_config.change_extrusion_role_gcode.value, m_writer.extruder()->id(), &config)
                     + "\n";
    }

    // extrude arc or line
    if (m_enable_extrusion_role_markers) {
        if (path.role() != m_last_extrusion_role) {
            char buf[32];
            sprintf(buf, ";_EXTRUSION_ROLE:%d\n", int(path.role()));
            gcode += buf;
      }
    }

    m_last_extrusion_role = path.role();

    // adds processor tags and updates processor tracking data
    // PrusaMultiMaterial::Writer may generate GCodeProcessor::Height_Tag lines without updating m_last_height
    // so, if the last role was erWipeTower we force export of GCodeProcessor::Height_Tag lines
    bool last_was_wipe_tower = (m_last_processor_extrusion_role == erWipeTower);
    char buf[64];
    assert(is_decimal_separator_point());

    if (path.role() != m_last_processor_extrusion_role) {
        m_last_processor_extrusion_role = path.role();
        sprintf(buf, ";%s%s\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role).c_str(), ExtrusionEntity::role_to_string(m_last_processor_extrusion_role).c_str());
        gcode += buf;
    }

    if (const float w0 = vw_path ? path.widths.front() : path.width; last_was_wipe_tower || m_last_width != w0) {
        m_last_width = w0;
        sprintf(buf, ";%s%g\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Width).c_str(), m_last_width);
        gcode += buf;
    }

#if ENABLE_GCODE_VIEWER_DATA_CHECKING
    if (last_was_wipe_tower || (m_last_mm3_per_mm != path.mm3_per_mm)) {
        m_last_mm3_per_mm = path.mm3_per_mm;
        sprintf(buf, ";%s%f\n", GCodeProcessor::Mm3_Per_Mm_Tag.c_str(), m_last_mm3_per_mm);
        gcode += buf;
    }
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING

    if (last_was_wipe_tower || std::abs(m_last_height - path.height) > EPSILON) {
        m_last_height = path.height;
        sprintf(buf, ";%s%g\n", GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Height).c_str(), m_last_height);
        gcode += buf;
    }
    
    // Orca: Dynamic PA
    // Post processor flag generation code segment when option to emit only at role changes is enabled
    // Variables published to the post processor:
    // 1) Tag to trigger a PA evaluation (because a role change was identified and the user has requested dynamic PA adjustments)
    // 2) Current extruder ID (to identify the PA model for the currently used extruder)
    // 3) mm3_per_mm value (to then multiply by the final model print speed after slowdown for cooling is applied)
    // 4) the current acceleration (to pass to the model for evaluation)
    // 5) whether this is an external perimeter (for future use)
    // 6) whether this segment is triggered because of a role change (to aid in calculation of average speed for the role)
    // This tag simplifies the creation of the gcode post processor while also keeping the feature decoupled from other tags.
    if (evaluate_adaptive_pa) {
        bool isOverhangPerimeter = (path.role() == erOverhangPerimeter);
        if (m_multi_flow_segment_path_average_mm3_per_mm > 0) {
            sprintf(buf, ";%sT%u MM3MM:%g ACCEL:%u BR:%d RC:%d OV:%d\n",
                    GCodeProcessor::reserved_tag(GCodeProcessor::ETags::PA_Change).c_str(),
                    m_writer.extruder()->id(),
                    m_multi_flow_segment_path_average_mm3_per_mm,
                    acceleration_i,
                    ((path.role() == erBridgeInfill) ||(path.role() == erOverhangPerimeter)),
                    role_change,
                    isOverhangPerimeter);
            gcode += buf;
        } else if(_mm3_per_mm >0 ){ // Triggered when extruding a single segment path (like a line).
                                    // Check if mm3_mm value is greater than zero as the wipe before external perimeter
                                    // is a zero mm3_mm path to force de-retraction to happen and we dont want
                                    // to issue a zero flow PA change command for this
            sprintf(buf, ";%sT%u MM3MM:%g ACCEL:%u BR:%d RC:%d OV:%d\n",
                    GCodeProcessor::reserved_tag(GCodeProcessor::ETags::PA_Change).c_str(),
                    m_writer.extruder()->id(),
                    _mm3_per_mm,
                    acceleration_i,
                    ((path.role() == erBridgeInfill) ||(path.role() == erOverhangPerimeter)),
                    role_change,
                    isOverhangPerimeter);
            gcode += buf;
        }
    }


    auto overhang_fan_threshold = EXTRUDER_CONFIG(overhang_fan_threshold);
    auto enable_overhang_bridge_fan = EXTRUDER_CONFIG(enable_overhang_bridge_fan);

    //    { "0%", Overhang_threshold_none },
    //    { "10%", Overhang_threshold_1_4 },
    //    { "25%", Overhang_threshold_2_4 },
    //    { "50%", Overhang_threshold_3_4 },
    //    { "75%", Overhang_threshold_4_4 },
    //    { "95%", Overhang_threshold_bridge }
    auto check_overhang_fan = [&overhang_fan_threshold](float overlap, ExtrusionRole role) {
      if (role == erBridgeInfill || role == erOverhangPerimeter) { // ORCA: Split out bridge infill to internal and external to apply separate fan settings
        return true;
      }
      switch (overhang_fan_threshold) {
      case (int)Overhang_threshold_1_4:
        return overlap <= 0.9f;
        break;
      case (int)Overhang_threshold_2_4:
        return overlap <= 0.75f;
        break;
      case (int)Overhang_threshold_3_4:
        return overlap <= 0.5f;
        break;
      case (int)Overhang_threshold_4_4:
        return overlap <= 0.25f;
        break;
      case (int)Overhang_threshold_bridge:
        return overlap <= 0.05f;
        break;
      case (int)Overhang_threshold_none:
        return is_external_perimeter(role);
        break;
      default:
        return false;
      }
    };

    std::string comment;
    if (m_enable_cooling_markers) {
        comment = ";_EXTRUDE_SET_SPEED";
        if (is_external_perimeter(path.role()))
            comment += ";_EXTERNAL_PERIMETER";
    }

    // Change fan speed based on current extrusion role
    auto append_role_based_fan_marker = [this, &gcode](const ExtrusionRole role, const std::string_view& marker_prefix, const bool fan_on) {
        assert(m_enable_cooling_markers);

        if (fan_on) {
            if (!m_is_role_based_fan_on[role]) {
                gcode += ";";
                gcode += marker_prefix;
                gcode += "_FAN_START\n";
                m_is_role_based_fan_on[role] = true;
            }
        } else {
            if (m_is_role_based_fan_on[role]) {
                gcode += ";";
                gcode += marker_prefix;
                gcode += "_FAN_END\n";
                m_is_role_based_fan_on[role] = false;
            }
        }
    };
    auto apply_role_based_fan_speed = [
        &path, &append_role_based_fan_marker,
        supp_interface_fan_speed = EXTRUDER_CONFIG(support_material_interface_fan_speed),
        ironing_fan_speed        = EXTRUDER_CONFIG(ironing_fan_speed)
    ] {
        append_role_based_fan_marker(erSupportMaterialInterface, "_SUPP_INTERFACE"sv,
                                     supp_interface_fan_speed >= 0 && path.role() == erSupportMaterialInterface);
        append_role_based_fan_marker(erIroning, "_IRONING"sv,
                                     ironing_fan_speed >= 0 && path.role() == erIroning);
    };

    if (!variable_speed) {
        // F is mm per minute.
        if( (std::abs(writer().get_current_speed() - F) > EPSILON) || (std::abs(_mm3_per_mm - m_last_mm3_mm) > EPSILON) ){
            // ORCA: Adaptive PA code segment when adjusting PA within the same feature
            // There is a speed change coming out of an overhang region
            // or a flow change, so emit the flag to evaluate PA for the upcomming extrusion
            // Emit tag before new speed is set so the post processor reads the next speed immediately and uses it.
            // Dont emit tag if it has just already been emitted from a role change above
            if(_mm3_per_mm >0 &&
               EXTRUDER_CONFIG(adaptive_pressure_advance) &&
               EXTRUDER_CONFIG(enable_pressure_advance) &&
               EXTRUDER_CONFIG(adaptive_pressure_advance_overhangs) &&
               !evaluate_adaptive_pa){
                if(writer().get_current_speed() > F){ // Ramping down speed - use overhang logic where the minimum speed is used between current and upcoming extrusion
                    if(m_config.gcode_comments){
                        sprintf(buf, "; Ramp down-non-variable\n");
                        gcode += buf;
                    }
                    sprintf(buf, ";%sT%u MM3MM:%g ACCEL:%u BR:%d RC:%d OV:%d\n",
                            GCodeProcessor::reserved_tag(GCodeProcessor::ETags::PA_Change).c_str(),
                            m_writer.extruder()->id(),
                            _mm3_per_mm,
                            acceleration_i,
                            ((path.role() == erBridgeInfill) ||(path.role() == erOverhangPerimeter)),
                            1, // Force a dummy "role change" & "overhang perimeter" for the post processor, as, while technically it is not a role change,
                            // the properties of the extrusion in the overhang are different so it behaves similarly to a role
                            // change for the Adaptive PA post processor.
                            1);
                }else{ // Ramping up speed - use baseline logic where max speed is used between current and upcoming extrusion
                    if(m_config.gcode_comments){ 
                        sprintf(buf, "; Ramp up-non-variable\n");
                        gcode += buf;
                    }
                    sprintf(buf, ";%sT%u MM3MM:%g ACCEL:%u BR:%d RC:%d OV:%d\n",
                            GCodeProcessor::reserved_tag(GCodeProcessor::ETags::PA_Change).c_str(),
                            m_writer.extruder()->id(),
                            _mm3_per_mm,
                            acceleration_i,
                            ((path.role() == erBridgeInfill) ||(path.role() == erOverhangPerimeter)),
                            1, // Force a dummy "role change" & "overhang perimeter" for the post processor, as, while technically it is not a role change,
                            // the properties of the extrusion in the overhang are different so it is technically similar to a role
                            // change for the Adaptive PA post processor.
                            0);
                }
                gcode += buf;
                m_last_mm3_mm = _mm3_per_mm;
            }
            // ORCA: End of adaptive PA code segment
        }
        
        gcode += m_writer.set_speed(F, "", comment);
        {
            if (m_enable_cooling_markers) {
                if (enable_overhang_bridge_fan) {
                    // BBS: Overhang_threshold_none means Overhang_threshold_1_4 and forcing cooling for all external
                    // perimeter
                    append_role_based_fan_marker(erOverhangPerimeter, "_OVERHANG"sv,
                                                 (overhang_fan_threshold == Overhang_threshold_none && is_external_perimeter(path.role())) ||
                                                 (path.role() == erBridgeInfill || path.role() == erOverhangPerimeter)); // ORCA: Add support for separate internal bridge fan speed control

                    // ORCA: Add support for separate internal bridge fan speed control
                    append_role_based_fan_marker(erInternalBridgeInfill, "_INTERNAL_BRIDGE"sv, path.role() == erInternalBridgeInfill);
                }

                apply_role_based_fan_speed();
            }
            // BBS: use G1 if not enable arc fitting or has no arc fitting result or in spiral_mode mode or we are doing sloped extrusion
            // Attention: G2 and G3 is not supported in spiral_mode mode
            if (!m_config.enable_arc_fitting || path.polyline.fitting_result.empty() || m_config.spiral_mode || sloped != nullptr) {
                double path_length = 0.;
                double total_length = sloped == nullptr ? 0. : path.polyline.length() * SCALING_FACTOR;
                size_t vw_seg = size_t(-1);
                for (const Line& line : path.polyline.lines()) {
                    ++ vw_seg; // indice del segmento, anche per quelli troppo corti che si saltano
                    std::string tempDescription = description;
                    const double line_length = line.length() * SCALING_FACTOR;
                    if (line_length < EPSILON)
                        continue;
                    path_length += line_length;
                    auto dE = e_per_mm * line_length * vw_factor(vw_seg);
                    gcode += vw_width_tag(vw_seg);
                    if (_needSAFC(path)) {
                        auto oldE = dE;
                        dE = m_small_area_infill_flow_compensator->modify_flow(line_length, dE, path.role());

                        if (m_config.gcode_comments && oldE > 0 && oldE != dE) {
                            tempDescription += Slic3r::format(" | Old Flow Value: %0.5f Length: %0.5f",oldE, line_length);
                        }
                    }
                    if (sloped == nullptr) {
                        // Normal extrusion
                        gcode += m_writer.extrude_to_xy(
                            this->point_to_gcode(line.b),
                            dE,
                            GCodeWriter::full_gcode_comment ? tempDescription : "", path.is_force_no_extrusion());
                    } else {
                        // Sloped extrusion
                        const auto [z_ratio, e_ratio] = sloped->interpolate(path_length / total_length);
                        Vec2d dest2d = this->point_to_gcode(line.b);
                        Vec3d dest3d(dest2d(0), dest2d(1), get_sloped_z(z_ratio));
                        gcode += m_writer.extrude_to_xyz(
                            dest3d,
                            dE * e_ratio,
                            GCodeWriter::full_gcode_comment ? tempDescription : "", path.is_force_no_extrusion());
                    }
                }
            } else {
                // BBS: start to generate gcode from arc fitting data which includes line and arc
                const std::vector<PathFittingData>& fitting_result = path.polyline.fitting_result;
                for (size_t fitting_index = 0; fitting_index < fitting_result.size(); fitting_index++) {
                    std::string tempDescription = description;
                    switch (fitting_result[fitting_index].path_type) {
                    case EMovePathType::Linear_move: {
                        size_t start_index = fitting_result[fitting_index].start_point_index;
                        size_t end_index = fitting_result[fitting_index].end_point_index;
                        for (size_t point_index = start_index + 1; point_index < end_index + 1; point_index++) {
                            tempDescription = description;
                            const Line line = Line(path.polyline.points[point_index - 1], path.polyline.points[point_index]);
                            const double line_length = line.length() * SCALING_FACTOR;
                            if (line_length < EPSILON)
                                continue;
                            auto dE = e_per_mm * line_length;
                            if (_needSAFC(path)) {
                                auto oldE = dE;
                                dE = m_small_area_infill_flow_compensator->modify_flow(line_length, dE, path.role());

                                if (m_config.gcode_comments && oldE > 0 && oldE != dE) {
                                    tempDescription += Slic3r::format(" | Old Flow Value: %0.5f Length: %0.5f",oldE, line_length);
                                }
                            }
                            gcode += m_writer.extrude_to_xy(
                                this->point_to_gcode(line.b),
                                dE,
                                GCodeWriter::full_gcode_comment ? tempDescription : "", path.is_force_no_extrusion());
                        }
                        break;
                    }
                    case EMovePathType::Arc_move_cw:
                    case EMovePathType::Arc_move_ccw: {
                        const ArcSegment& arc = fitting_result[fitting_index].arc_data;
                        const double arc_length = fitting_result[fitting_index].arc_data.length * SCALING_FACTOR;
                        if (arc_length < EPSILON)
                            continue;
                        const Vec2d center_offset = this->point_to_gcode(arc.center) - this->point_to_gcode(arc.start_point);
                        auto dE = e_per_mm * arc_length;
                        if (_needSAFC(path)) {
                            auto oldE = dE;
                            dE = m_small_area_infill_flow_compensator->modify_flow(arc_length, dE, path.role());

                            if (m_config.gcode_comments && oldE > 0 && oldE != dE) {
                                tempDescription += Slic3r::format(" | Old Flow Value: %0.5f Length: %0.5f",oldE, arc_length);
                            }
                        }
                        gcode += m_writer.extrude_arc_to_xy(
                            this->point_to_gcode(arc.end_point),
                            center_offset,
                            dE,
                            arc.direction == ArcDirection::Arc_Dir_CCW,
                            GCodeWriter::full_gcode_comment ? tempDescription : "", path.is_force_no_extrusion());
                        break;
                    }
                    default:
                        // BBS: should never happen that a empty path_type has been stored
                        assert(0);
                        break;
                    }
                }
            }
        }
    } else {
        double last_set_speed = new_points[0].speed * 60.0;

        double total_length = 0;
        if (sloped != nullptr) {
            // Calculate total extrusion length
            Points p;
            p.reserve(new_points.size());
            std::transform(new_points.begin(), new_points.end(), std::back_inserter(p), [](const ProcessedPoint& pp) { return pp.p; });
            Polyline l(p);
            total_length = l.length() * SCALING_FACTOR;
        }
        gcode += m_writer.set_speed(last_set_speed, "", comment);
        Vec2d prev = this->point_to_gcode_quantized(new_points[0].p);
        bool pre_fan_enabled = false;
        bool cur_fan_enabled = false;
        if( m_enable_cooling_markers && enable_overhang_bridge_fan)
            pre_fan_enabled = check_overhang_fan(new_points[0].overlap, path.role());
        
        if(path.role() == erInternalBridgeInfill) // ORCA: Add support for separate internal bridge fan speed control
            pre_fan_enabled = true;

        double path_length = 0.;
        // Ginger: per il cordone a larghezza variabile, segmento originale di ogni tratto ricampionato.
        std::vector<double> vw_cum;
        size_t              vw_j = 0;
        double              vw_s = 0.;
        if (vw_path) {
            vw_cum.assign(path.polyline.points.size(), 0.);
            for (size_t k = 1; k < path.polyline.points.size(); ++ k)
                vw_cum[k] = vw_cum[k - 1] + (path.polyline.points[k] - path.polyline.points[k - 1]).cast<double>().norm();
        }
        for (size_t i = 1; i < new_points.size(); i++) {
            std::string tempDescription = description;
            const ProcessedPoint &processed_point = new_points[i];
            const ProcessedPoint &pre_processed_point = new_points[i-1];
            if (vw_path) {
                const double l   = (processed_point.p - pre_processed_point.p).cast<double>().norm();
                const double mid = vw_s + 0.5 * l;
                while (vw_j + 2 < vw_cum.size() && vw_cum[vw_j + 1] < mid)
                    ++ vw_j;
                vw_s += l;
            }
            Vec2d p = this->point_to_gcode_quantized(processed_point.p);
            if (m_enable_cooling_markers) {
                if (enable_overhang_bridge_fan) {
                    cur_fan_enabled = check_overhang_fan(processed_point.overlap, path.role());
                    append_role_based_fan_marker(erOverhangPerimeter, "_OVERHANG"sv, pre_fan_enabled && cur_fan_enabled);
                    pre_fan_enabled = cur_fan_enabled;

                    // ORCA: Add support for separate internal bridge fan speed control
                    append_role_based_fan_marker(erInternalBridgeInfill, "_INTERNAL_BRIDGE"sv, path.role() == erInternalBridgeInfill);
                }

                apply_role_based_fan_speed();
            }

            const double line_length = (p - prev).norm();
            if(line_length < EPSILON)
                continue;
            path_length += line_length;
            double new_speed = pre_processed_point.speed * 60.0;
            
            if ((std::abs(last_set_speed - new_speed) > EPSILON) || (std::abs(_mm3_per_mm - m_last_mm3_mm) > EPSILON)) {
                // ORCA: Adaptive PA code segment when adjusting PA within the same feature
                // There is a speed change or flow change so emit the flag to evaluate PA for the upcomming extrusion
                // Emit tag before new speed is set so the post processor reads the next speed immediately and uses it.
                if(_mm3_per_mm >0   &&
                   EXTRUDER_CONFIG(adaptive_pressure_advance) &&
                   EXTRUDER_CONFIG(enable_pressure_advance) &&
                   EXTRUDER_CONFIG(adaptive_pressure_advance_overhangs) ){
                    if(last_set_speed > new_speed){ // Ramping down speed - use overhang logic where the minimum speed is used between current and upcoming extrusion
                        if(m_config.gcode_comments) {
                            sprintf(buf, "; Ramp up-variable\n");
                            gcode += buf;
                        }
                        sprintf(buf, ";%sT%u MM3MM:%g ACCEL:%u BR:%d RC:%d OV:%d\n",
                                GCodeProcessor::reserved_tag(GCodeProcessor::ETags::PA_Change).c_str(),
                                m_writer.extruder()->id(),
                                _mm3_per_mm,
                                acceleration_i,
                                ((path.role() == erBridgeInfill) ||(path.role() == erOverhangPerimeter)),
                                1, // Force a dummy "role change" & "overhang perimeter" for the post processor, as, while technically it is not a role change,
                                // the properties of the extrusion in the overhang are different so it is technically similar to a role
                                // change for the Adaptive PA post processor.
                                1);
                    }else{ // Ramping up speed - use baseline logic where max speed is used between current and upcoming extrusion
                        if(m_config.gcode_comments) {
                            sprintf(buf, "; Ramp down-variable\n");
                            gcode += buf;
                        }
                        sprintf(buf, ";%sT%u MM3MM:%g ACCEL:%u BR:%d RC:%d OV:%d\n",
                                GCodeProcessor::reserved_tag(GCodeProcessor::ETags::PA_Change).c_str(),
                                m_writer.extruder()->id(),
                                _mm3_per_mm,
                                acceleration_i,
                                ((path.role() == erBridgeInfill) ||(path.role() == erOverhangPerimeter)),
                                1, // Force a dummy "role change" & "overhang perimeter" for the post processor, as, while technically it is not a role change,
                                // the properties of the extrusion in the overhang are different so it is technically similar to a role
                                // change for the Adaptive PA post processor.
                                0);
                    }
                    gcode += buf;
                    m_last_mm3_mm = _mm3_per_mm;
                }
            }// ORCA: End of adaptive PA code segment
            
            // Ignore small speed variations - emit speed change if the delta between current and new is greater than 60mm/min / 1mm/sec
            // Reset speed to F if delta to F is less than 1mm/sec
            if ((std::abs(last_set_speed - new_speed) > 60)) {
                gcode += m_writer.set_speed(new_speed, "", comment);
                last_set_speed = new_speed;
            } else if ((std::abs(F - new_speed) <= 60)) {
                gcode += m_writer.set_speed(F, "", comment);
                last_set_speed = F;
            }
            auto dE = e_per_mm * line_length * vw_factor(vw_j);
            gcode += vw_width_tag(vw_j);
            if (_needSAFC(path)) {
                auto oldE = dE;
                dE = m_small_area_infill_flow_compensator->modify_flow(line_length, dE, path.role());

                if (m_config.gcode_comments && oldE > 0 && oldE != dE) {
                    tempDescription += Slic3r::format(" | Old Flow Value: %0.5f Length: %0.5f",oldE, line_length);
                }
            }
            if (sloped == nullptr) {
                // Normal extrusion
                gcode += m_writer.extrude_to_xy(p, dE, GCodeWriter::full_gcode_comment ? tempDescription : "");
            } else {
                // Sloped extrusion
                const auto [z_ratio, e_ratio] = sloped->interpolate(path_length / total_length);
                Vec3d dest3d(p(0), p(1), get_sloped_z(z_ratio));
                gcode += m_writer.extrude_to_xyz(dest3d, dE * e_ratio, GCodeWriter::full_gcode_comment ? tempDescription : "");
            }

            prev = p;

        }
    }
    if (m_enable_cooling_markers) {
            gcode += ";_EXTRUDE_END\n";
    }

    if (path.role() != ExtrusionRole::erGapFill) {
      m_last_notgapfill_extrusion_role = path.role();
    }

    this->set_last_pos(path.last_point());
    return gcode;
}

//Orca: get string name of extrusion role. used for change_extruder_role_gcode
std::string GCode::extrusion_role_to_string_for_parser(const ExtrusionRole & role)
{
    switch (role) {
        case erPerimeter: return "Perimeter";
        case erExternalPerimeter: return "ExternalPerimeter";
        case erOverhangPerimeter: return "OverhangPerimeter";
        case erInternalInfill: return "InternalInfill";
        case erSolidInfill: return "SolidInfill";
        case erTopSolidInfill: return "TopSolidInfill";
        case erBottomSurface: return "BottomSurface";
        case erBridgeInfill:
        case erInternalBridgeInfill: return "BridgeInfill";
        case erGapFill: return "GapFill";
        case erIroning: return "Ironing";
        case erSkirt: return "Skirt";
        case erBrim: return "Brim";
        case erSupportMaterial: return "SupportMaterial";
        case erSupportMaterialInterface: return "SupportMaterialInterface";
        case erSupportTransition: return "SupportTransition";
        case erWipeTower: return "WipeTower";
        case erCustom:
        case erMixed:
        case erCount:
        case erNone:
        default: return "Mixed";
    }
}

std::string encodeBase64(uint64_t value)
{
    //Always use big endian mode
    uint8_t src[8];
    for (size_t i = 0; i < 8; i++)
        src[i] = (value >> (8 * i)) & 0xff;

    std::string dest;
    dest.resize(boost::beast::detail::base64::encoded_size(sizeof(src)));
    dest.resize(boost::beast::detail::base64::encode(&dest[0], src, sizeof(src)));
    return dest;
}

std::string GCode::_encode_label_ids_to_base64(std::vector<size_t> ids)
{
    assert(m_label_objects_ids.size() < 64);

    uint64_t bitset = 0;
    for (size_t id : ids) {
        auto index = std::lower_bound(m_label_objects_ids.begin(), m_label_objects_ids.end(), id);
        if (index != m_label_objects_ids.end() && *index == id)
            bitset |= (1ull << (index - m_label_objects_ids.begin()));
        else
            throw Slic3r::LogicError("Unknown label object id!");
    }
    if (bitset == 0)
        throw Slic3r::LogicError("Label object id error!");

    return encodeBase64(bitset);
}

// This method accepts &point in print coordinates.
std::string GCode::travel_to(const Point& point, ExtrusionRole role, std::string comment, double z/* = DBL_MAX*/)
{
    /*  Define the travel move as a line between current position and the taget point.
        This is expressed in print coordinates, so it will need to be translated by
        this->origin in order to get G-code coordinates.  */
    Polyline travel { this->last_pos(), point };

    // check whether a straight travel move would need retraction
    LiftType lift_type = LiftType::SpiralLift;
    bool needs_retraction = this->needs_retraction(travel, role, lift_type);
    // check whether wipe could be disabled without causing visible stringing
    bool could_be_wipe_disabled       = false;
    // Save state of use_external_mp_once for the case that will be needed to call twice m_avoid_crossing_perimeters.travel_to.
    const bool used_external_mp_once  = m_avoid_crossing_perimeters.used_external_mp_once();
    std::string gcode;

    // Orca: we don't need to optimize the Klipper as only set once
    double jerk_to_set = 0.0;
    unsigned int acceleration_to_set = 0;
    if (this->on_first_layer()) {
        if (m_config.default_acceleration.value > 0 && m_config.initial_layer_acceleration.value > 0) {
            acceleration_to_set = (unsigned int) floor(m_config.initial_layer_acceleration.value + 0.5);
        }
        if (m_config.default_jerk.value > 0 && m_config.initial_layer_jerk.value > 0) {
            jerk_to_set = m_config.initial_layer_jerk.value;
        }
    } else {
        if (m_config.default_acceleration.value > 0 && m_config.travel_acceleration.value > 0) {
            acceleration_to_set = (unsigned int) floor(m_config.travel_acceleration.value + 0.5);
        }
        if (m_config.default_jerk.value > 0 && m_config.travel_jerk.value > 0) {
            jerk_to_set = m_config.travel_jerk.value;
        }
    }
    if (m_writer.get_gcode_flavor() == gcfKlipper) {
        gcode += m_writer.set_accel_and_jerk(acceleration_to_set, jerk_to_set);
    } else {
        gcode += m_writer.set_travel_acceleration(acceleration_to_set);
        gcode += m_writer.set_jerk_xy(jerk_to_set);
    }

    // if a retraction would be needed, try to use reduce_crossing_wall to plan a
    // multi-hop travel path inside the configuration space
    if (m_config.reduce_crossing_wall
        && !m_avoid_crossing_perimeters.disabled_once()
        && m_writer.is_current_position_clear())
        //BBS: don't generate detour travel paths when current position is unclea
    {
        travel = m_avoid_crossing_perimeters.travel_to(*this, point, &could_be_wipe_disabled);
        // check again whether the new travel path still needs a retraction
        needs_retraction = this->needs_retraction(travel, role, lift_type);
        //if (needs_retraction && m_layer_index > 1) exit(0);
    }

    // Re-allow reduce_crossing_wall for the next travel moves
    m_avoid_crossing_perimeters.reset_once_modifiers();

    // generate G-code for the travel move
    if (needs_retraction) {
        // ORCA: Fix scenario where wipe is disabled when avoid crossing perimeters was enabled even though a retraction move was performed.
        // This replicates the existing behaviour of always wiping when retracting
        /*if (m_config.reduce_crossing_wall && could_be_wipe_disabled)
            m_wipe.reset_path();*/

        Point last_post_before_retract = this->last_pos();
        gcode += this->retract(false, false, lift_type, role);
        // When "Wipe while retracting" is enabled, then extruder moves to another position, and travel from this position can cross perimeters.
        // Because of it, it is necessary to call avoid crossing perimeters again with new starting point after calling retraction()
        // FIXME Lukas H.: Try to predict if this second calling of avoid crossing perimeters will be needed or not. It could save computations.
        if (last_post_before_retract != this->last_pos() && m_config.reduce_crossing_wall) {
            // If in the previous call of m_avoid_crossing_perimeters.travel_to was use_external_mp_once set to true restore this value for next call.
            if (used_external_mp_once)
                m_avoid_crossing_perimeters.use_external_mp_once();
            travel = m_avoid_crossing_perimeters.travel_to(*this, point);
            // If state of use_external_mp_once was changed reset it to right value.
            if (used_external_mp_once)
                m_avoid_crossing_perimeters.reset_once_modifiers();
        }
    } else {
        // Reset the wipe path when traveling, so one would not wipe along an old path.
        m_wipe.reset_path();
        // if (m_config.reduce_crossing_wall) {
        //     // If in the previous call of m_avoid_crossing_perimeters.travel_to was use_external_mp_once set to true restore this value for next call.
        //     if (used_external_mp_once) m_avoid_crossing_perimeters.use_external_mp_once();
        //     travel = m_avoid_crossing_perimeters.travel_to(*this, point);
        //     // If state of use_external_mp_once was changed reset it to right value.
        //     if (used_external_mp_once) m_avoid_crossing_perimeters.reset_once_modifiers();
        // }
    }
        

    // if needed, write the gcode_label_objects_end then gcode_label_objects_start
    m_writer.add_object_change_labels(gcode);

    // use G1 because we rely on paths being straight (G0 may make round paths)
    if (travel.size() >= 2) {
        // Orca: use `travel_to_xyz` to ensure we start at the correct z, in case we moved z in custom/filament change gcode
        if (false/*m_spiral_vase*/) {
            // No lazy z lift for spiral vase mode
            for (size_t i = 1; i < travel.size(); ++i) {
                gcode += m_writer.travel_to_xy(this->point_to_gcode(travel.points[i]), comment);
            }
        } else {
            if (travel.size() == 2) {
                // No extra movements emitted by avoid_crossing_perimeters, simply move to the end point with z change
                const auto& dest2d = this->point_to_gcode(travel.points.back());
                Vec3d dest3d(dest2d(0), dest2d(1), z == DBL_MAX ? m_nominal_z : z);
                gcode += m_writer.travel_to_xyz(dest3d, comment, m_need_change_layer_lift_z);
                m_need_change_layer_lift_z = false;
            } else {
                // Extra movements emitted by avoid_crossing_perimeters, lift the z to normal height at the beginning, then apply the z
                // ratio at the last point
                for (size_t i = 1; i < travel.size(); ++i) {
                    if (i == 1) {
                        // Lift to normal z at beginning
                        Vec2d dest2d = this->point_to_gcode(travel.points[i]);
                        Vec3d dest3d(dest2d(0), dest2d(1), m_nominal_z);
                        gcode += m_writer.travel_to_xyz(dest3d, comment, m_need_change_layer_lift_z);
                        m_need_change_layer_lift_z = false;
                    } else if (z != DBL_MAX && i == travel.size() - 1) {
                        // Apply z_ratio for the very last point
                        Vec2d dest2d = this->point_to_gcode(travel.points[i]);
                        Vec3d dest3d(dest2d(0), dest2d(1), z);
                        gcode += m_writer.travel_to_xyz(dest3d, comment);
                    } else {
                        // For all points in between, no z change
                        gcode += m_writer.travel_to_xy(this->point_to_gcode(travel.points[i]), comment);
                    }
                }
            }
        }
        this->set_last_pos(travel.points.back());
    }

    return gcode;
}

//BBS
LiftType GCode::to_lift_type(ZHopType z_hop_types) {
    switch (z_hop_types)
    {
    case ZHopType::zhtNormal:
        return LiftType::NormalLift;
    case ZHopType::zhtSlope:
        return LiftType::LazyLift;
    case ZHopType::zhtSpiral:
        return LiftType::SpiralLift;
    default:
        // if no corresponding lift type, use normal lift
        return LiftType::NormalLift;
    }
};

bool GCode::needs_retraction(const Polyline &travel, ExtrusionRole role, LiftType& lift_type)
{
    // Pellet screw law (Ginger): every travel the stage counts as a STOP (>= stop_travel_mm) "retracts" (retraction 0: only
    // the lift) with a NORMAL lift - no minimum-travel / infill / support-island skip, no slope or spiral lift. After the
    // law's END and exit the head must leave vertically: a missing or lazy lift drags the strand that does not cut and
    // carries the bead away (stampa A sA1, 2026-10-18). Shorter travels stay inside the run, as the stage sees them.
    if (PelletScrewLaw::enabled(m_config)) {
        lift_type = LiftType::NormalLift;
        // 0.01 mm margin: the stage measures the travel on the G-code coordinates rounded to 3 decimals, so a travel the
        // slicer sees as 2.9999 mm can be 3.000 there (flange V13 2026-11-13: "stop by a travel at layer height (no Z
        // lift)"). Lifting a little earlier is safe: a Z move is a stop for the stage anyway (with stop_travel_counts_z
        // the lift adds z_hop to the gap the stage measures, so it is one there too).
        // stop_travel_counts_z: the layer change Z goes with the first travel of the layer (travel_to_xyz) and the stage
        // adds it to the gap, so it is added here too.
        double travel_len = travel.length();
        if (PelletScrewLaw::active_stop_travel_counts_z() && m_need_change_layer_lift_z)
            travel_len += scale_(m_last_height);
        return travel_len >= scale_(PelletScrewLaw::active_stop_travel_mm() - 0.01);
    }
    if (travel.length() < scale_(EXTRUDER_CONFIG(retraction_minimum_travel))) {
        // skip retraction if the move is shorter than the configured threshold
        return false;
    }

    //BBS: input travel polyline must be in current plate coordinate system
    auto is_through_overhang = [this](const Polyline& travel) {
        BoundingBox travel_bbox = get_extents(travel);
        travel_bbox.inflated(1);
        travel_bbox.defined = true;

        // do not scale for z
        const float protect_z = 0.4;
        std::pair<float, float> z_range;
        z_range.second = m_layer ? m_layer->print_z : 0.f;
        z_range.first = std::max(0.f, z_range.second - protect_z);
        std::vector<LayerPtrs> layers_of_objects;
        std::vector<BoundingBox> boundingBox_for_objects;
        VecOfPoints objects_instances_shift;
        std::vector<size_t> idx_of_object_sorted = m_curr_print->layers_sorted_for_object(z_range.first, z_range.second, layers_of_objects, boundingBox_for_objects, objects_instances_shift);

        std::vector<bool> is_layers_of_objects_sorted(layers_of_objects.size(), false);

        for (size_t idx : idx_of_object_sorted) {
            for (const Point & instance_shift : objects_instances_shift[idx]) {
                BoundingBox instance_bbox = boundingBox_for_objects[idx];
                if (!instance_bbox.defined)  //BBS: Don't need to check when bounding box of overhang area is empty(undefined)
                    continue;

                instance_bbox.offset(scale_(EPSILON));
                instance_bbox.translate(instance_shift.x(), instance_shift.y());
                if (!instance_bbox.overlap(travel_bbox))
                    continue;

                Polygons temp;
                temp.emplace_back(std::move(instance_bbox.polygon()));
                if (intersection_pl(travel, temp).empty())
                    continue;

                if (!is_layers_of_objects_sorted[idx]) {
                    std::sort(layers_of_objects[idx].begin(), layers_of_objects[idx].end(), [](auto left, auto right) { return left->loverhangs_bbox.area() > right->loverhangs_bbox.area();});
                    is_layers_of_objects_sorted[idx] = true;
                }

                for (const auto& layer : layers_of_objects[idx]) {
                    for (ExPolygon overhang : layer->loverhangs) {
                        overhang.translate(instance_shift);
                        BoundingBox bbox1 = get_extents(overhang);

                        if (!bbox1.overlap(travel_bbox))
                            continue;

                        if (intersection_pl(travel, overhang).empty())
                            continue;

                        return true;
                    }
                }
            }
        }
        return false;
    };

    float max_z_hop = 0.f;
    for (int i = 0; i < m_config.z_hop.size(); i++)
        max_z_hop = std::max(max_z_hop, (float)m_config.z_hop.get_at(i));
    float travel_len_thresh = scale_(max_z_hop / tan(this->writer().extruder()->travel_slope()));
    float accum_len = 0.f;
    Polyline clipped_travel;

    clipped_travel.append(Polyline(travel.points[0], travel.points[1]));
    if (clipped_travel.length() > travel_len_thresh)
        clipped_travel.points.back() = clipped_travel.points.front()+(clipped_travel.points.back() - clipped_travel.points.front()) * (travel_len_thresh / clipped_travel.length());
    //BBS: translate to current plate coordinate system
    clipped_travel.translate(Point::new_scale(double(m_origin.x() - m_writer.get_xy_offset().x()), double(m_origin.y() - m_writer.get_xy_offset().y())));

    //BBS: force to retract when leave from external perimeter for a long travel
    //Better way is judging whether the travel move direction is same with last extrusion move.
    if (is_perimeter(m_last_processor_extrusion_role) && m_last_processor_extrusion_role != erPerimeter) {
        if (ZHopType(EXTRUDER_CONFIG(z_hop_types)) == ZHopType::zhtAuto) {
            lift_type = is_through_overhang(clipped_travel) ? LiftType::SpiralLift : LiftType::LazyLift;
        }
        else {
            lift_type = to_lift_type(ZHopType(EXTRUDER_CONFIG(z_hop_types)));
        }
        return true;
    }

    // Ginger ("deve fare la retrazione se no cola in giro"): col pellet il supporto RETRAE come tutto il
    // resto (regola generale, retraction_minimum_travel). Upstream saltava la retrazione per i travel dentro un'isola di
    // support e dentro le aree base dei tree interni (con una nota upstream sull'oozing): tolto. Sul percorso rimandato di
    // Minimum travels non scattava comunque.
    //BBS: need retract when long moving to print perimeter to avoid dropping of material
    if (!is_perimeter(role) && m_config.reduce_infill_retraction && m_layer != nullptr &&
        m_config.sparse_infill_density.value > 0 && m_retract_when_crossing_perimeters.travel_inside_internal_regions(*m_layer, travel))
        // Skip retraction if travel is contained in an internal slice *and*
        // internal infill is enabled (so that stringing is entirely not visible).
        //FIXME any_internal_region_slice_contains() is potentionally very slow, it shall test for the bounding boxes first.
        return false;

    // retract if reduce_infill_retraction is disabled or doesn't apply when role is perimeter
    if (ZHopType(EXTRUDER_CONFIG(z_hop_types)) == ZHopType::zhtAuto) {
        lift_type = is_through_overhang(clipped_travel) ? LiftType::SpiralLift : LiftType::LazyLift;
    }
    else {
        lift_type = to_lift_type(ZHopType(EXTRUDER_CONFIG(z_hop_types)));
    }
    return true;
}

std::string GCode::retract(bool toolchange, bool is_last_retraction, LiftType lift_type, ExtrusionRole role)
{
    std::string gcode;

    if (m_writer.extruder() == nullptr)
        return gcode;

    // wipe (if it's enabled for this extruder and we have a stored wipe path and no-zero wipe distance)
    if (EXTRUDER_CONFIG(wipe) && m_wipe.has_path() && scale_(EXTRUDER_CONFIG(wipe_distance)) > SCALED_EPSILON) {
        Wipe::RetractionValues wipeRetractions = m_wipe.calculateWipeRetractionLengths(*this, toolchange);
        gcode += toolchange ? m_writer.retract_for_toolchange(true,wipeRetractions.retractLengthBeforeWipe) : m_writer.retract(true, wipeRetractions.retractLengthBeforeWipe);
        gcode += m_wipe.wipe(*this,wipeRetractions.retractLengthDuringWipe, toolchange, is_last_retraction);
    }

    /*  The parent class will decide whether we need to perform an actual retraction
        (the extruder might be already retracted fully or partially). We call these
        methods even if we performed wipe, since this will ensure the entire retraction
        length is honored in case wipe path was too short.  */
    if ((!this->on_first_layer()  || this->config().bottom_surface_pattern != InfillPattern::ipHilbertCurve) &&
	    (role != erTopSolidInfill || this->config().top_surface_pattern    != InfillPattern::ipHilbertCurve))
        gcode += toolchange ? m_writer.retract_for_toolchange() : m_writer.retract();

    gcode += m_writer.reset_e();
    // Orca: check if should + can lift (roughly from SuperSlicer)
    RetractLiftEnforceType retract_lift_type = RetractLiftEnforceType(EXTRUDER_CONFIG(retract_lift_enforce));

    bool needs_lift = toolchange
        || m_writer.extruder()->retraction_length() > 0
        || m_config.use_firmware_retraction
        // Pellet screw law (Ginger), MVP stage: Z lift at every stop even with retraction 0.
        || PelletScrewLaw::enabled(m_config);

    bool last_fill_extrusion_role_top_infill = (this->m_last_notgapfill_extrusion_role == ExtrusionRole::erTopSolidInfill || this->m_last_notgapfill_extrusion_role == ExtrusionRole::erIroning);

    // assume we can lift on retraction; conditions left explicit 
    bool can_lift = true;

    if (retract_lift_type == RetractLiftEnforceType::rletAllSurfaces) {
        can_lift = true;
    }
    else if (this->m_layer_index == 0 && (retract_lift_type == RetractLiftEnforceType::rletBottomOnly || retract_lift_type == RetractLiftEnforceType::rletTopAndBottom)) {
        can_lift = true;
    }
    else if (retract_lift_type == RetractLiftEnforceType::rletTopOnly || retract_lift_type == RetractLiftEnforceType::rletTopAndBottom) {
        can_lift = last_fill_extrusion_role_top_infill;
    }
    else {
        can_lift = false;
    }

    // Pellet screw law (Ginger): lift at every stop whatever retract_lift_enforce says
    if (PelletScrewLaw::enabled(m_config))
        can_lift = true;

    if (needs_lift && can_lift) {
        gcode += m_writer.lift(lift_type, m_spiral_vase != nullptr);
    }

    return gcode;
}

std::string GCode::set_extruder(unsigned int extruder_id, double print_z, bool by_object)
{
    if (!m_writer.need_toolchange(extruder_id))
        return "";

    // if we are running a single-extruder setup, just set the extruder and return nothing
    if (!m_writer.multiple_extruders) {
        this->placeholder_parser().set("current_extruder", extruder_id);

        std::string gcode;
        // Append the filament start G-code.
        const std::string &filament_start_gcode = m_config.filament_start_gcode.get_at(extruder_id);
        if (! filament_start_gcode.empty()) {
            // Process the filament_start_gcode for the filament.
            DynamicConfig config;
            config.set_key_value("layer_num", new ConfigOptionInt(m_layer_index));
            config.set_key_value("layer_z", new ConfigOptionFloat(this->writer().get_position().z() - m_config.z_offset.value));
            config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
            config.set_key_value("filament_extruder_id", new ConfigOptionInt(int(extruder_id)));
            config.set_key_value("retraction_distance_when_cut",
                                 new ConfigOptionFloat(m_config.retraction_distances_when_cut.get_at(extruder_id)));
            config.set_key_value("long_retraction_when_cut", new ConfigOptionBool(m_config.long_retractions_when_cut.get_at(extruder_id)));

            gcode += this->placeholder_parser_process("filament_start_gcode", filament_start_gcode, extruder_id, &config);
            check_add_eol(gcode);
        }
        if (m_config.enable_pressure_advance.get_at(extruder_id)) {
            gcode += m_writer.set_pressure_advance(m_config.pressure_advance.get_at(extruder_id));
            // Orca: Adaptive PA
            // Reset Adaptive PA processor last PA value
            m_pa_processor->resetPreviousPA(m_config.pressure_advance.get_at(extruder_id));
        }

        if (m_config.use_extruder_rotation_volume.value) {
            gcode += m_writer.add_rotation_volume(extruder_id, m_config.extruder_rotation_volume.get_at(extruder_id));
            if (m_config.use_active_pellet_feeding.value) {
                gcode += m_writer.add_rotation_volume(m_config.active_feeder_motor_name.get_at(extruder_id),
                                                      m_config.mixing_stepper_rotation_volume.get_at(extruder_id));
            }
        }

        gcode += m_writer.toolchange(extruder_id);
        return gcode;
    }

    // BBS. Should be placed before retract.
    m_toolchange_count++;

    // prepend retraction on the current extruder
    std::string gcode = this->retract(true, false);

    // Always reset the extrusion path, even if the tool change retract is set to zero.
    m_wipe.reset_path();

    // BBS: insert skip object label before change filament while by object
    if (by_object)
        m_writer.add_object_change_labels(gcode);

    if (m_writer.extruder() != nullptr) {
        // Process the custom filament_end_gcode. set_extruder() is only called if there is no wipe tower
        // so it should not be injected twice.
        unsigned int        old_extruder_id     = m_writer.extruder()->id();
        const std::string  &filament_end_gcode  = m_config.filament_end_gcode.get_at(old_extruder_id);
        if (! filament_end_gcode.empty()) {
            DynamicConfig config;
            config.set_key_value("layer_num", new ConfigOptionInt(m_layer_index));
            config.set_key_value("layer_z",   new ConfigOptionFloat(m_writer.get_position().z() - m_config.z_offset.value));
            config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
            config.set_key_value("filament_extruder_id", new ConfigOptionInt(int(old_extruder_id)));
            gcode += placeholder_parser_process("filament_end_gcode", filament_end_gcode, old_extruder_id, &config);
            check_add_eol(gcode);
        }
    }


    // If ooze prevention is enabled, park current extruder in the nearest
    // standby point and set it to the standby temperature.
    if (m_ooze_prevention.enable && m_writer.extruder() != nullptr)
        gcode += m_ooze_prevention.pre_toolchange(*this);

    // BBS
    float new_retract_length = m_config.retraction_length.get_at(extruder_id);
    float new_retract_length_toolchange = m_config.retract_length_toolchange.get_at(extruder_id);
    int new_filament_temp = this->on_first_layer() ? m_config.nozzle_temperature_initial_layer.get_at(extruder_id): m_config.nozzle_temperature.get_at(extruder_id);
    // BBS: if print_z == 0 use first layer temperature
    if (abs(print_z) < EPSILON)
        new_filament_temp = m_config.nozzle_temperature_initial_layer.get_at(extruder_id);

    Vec3d nozzle_pos = m_writer.get_position();
    float old_retract_length, old_retract_length_toolchange, wipe_volume;
    int old_filament_temp, old_filament_e_feedrate;

    float filament_area = float((M_PI / 4.f) * pow(m_config.filament_diameter.get_at(extruder_id), 2));
    //BBS: add handling for filament change in start gcode
    int previous_extruder_id = -1;
    if (m_writer.extruder() != nullptr || m_start_gcode_filament != -1) {
        std::vector<float> flush_matrix(cast<float>(m_config.flush_volumes_matrix.values));
        const unsigned int number_of_extruders = (unsigned int)(sqrt(flush_matrix.size()) + EPSILON);
        if (m_writer.extruder() != nullptr)
            assert(m_writer.extruder()->id() < number_of_extruders);
        else
            assert(m_start_gcode_filament < number_of_extruders);

        previous_extruder_id = m_writer.extruder() != nullptr ? m_writer.extruder()->id() : m_start_gcode_filament;
        old_retract_length = m_config.retraction_length.get_at(previous_extruder_id);
        old_retract_length_toolchange = m_config.retract_length_toolchange.get_at(previous_extruder_id);
        old_filament_temp = this->on_first_layer()? m_config.nozzle_temperature_initial_layer.get_at(previous_extruder_id) : m_config.nozzle_temperature.get_at(previous_extruder_id);
        //Orca: always calculate wipe volume and hence provide correct flush_length, so that MMU devices with cutter and purge bin (e.g. ERCF_v2 with a filament cutter or Filametrix can take advantage of it)
        wipe_volume = flush_matrix[previous_extruder_id * number_of_extruders + extruder_id];
        wipe_volume *= m_config.flush_multiplier;

        old_filament_e_feedrate = (int)(60.0 * m_config.filament_max_volumetric_speed.get_at(previous_extruder_id) / filament_area);
        old_filament_e_feedrate = old_filament_e_feedrate == 0 ? 100 : old_filament_e_feedrate;
        //BBS: must clean m_start_gcode_filament
        m_start_gcode_filament = -1;
    } else {
        old_retract_length = 0.f;
        old_retract_length_toolchange = 0.f;
        old_filament_temp = 0;
        wipe_volume = 0.f;
        old_filament_e_feedrate = 200;
    }
    float wipe_length = wipe_volume / filament_area;
    int new_filament_e_feedrate = (int)(60.0 * m_config.filament_max_volumetric_speed.get_at(extruder_id) / filament_area);
    new_filament_e_feedrate = new_filament_e_feedrate == 0 ? 100 : new_filament_e_feedrate;

    DynamicConfig dyn_config;
    dyn_config.set_key_value("previous_extruder", new ConfigOptionInt(previous_extruder_id));
    dyn_config.set_key_value("next_extruder", new ConfigOptionInt((int)extruder_id));
    dyn_config.set_key_value("layer_num", new ConfigOptionInt(m_layer_index));
    dyn_config.set_key_value("layer_z", new ConfigOptionFloat(print_z));
    dyn_config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
    dyn_config.set_key_value("relative_e_axis", new ConfigOptionBool(m_config.use_relative_e_distances));
    dyn_config.set_key_value("toolchange_count", new ConfigOptionInt((int)m_toolchange_count));
    //BBS: fan speed is useless placeholer now, but we don't remove it to avoid
    //slicing error in old change_filament_gcode in old 3MF
    dyn_config.set_key_value("fan_speed", new ConfigOptionInt((int)0));
    dyn_config.set_key_value("old_retract_length", new ConfigOptionFloat(old_retract_length));
    dyn_config.set_key_value("new_retract_length", new ConfigOptionFloat(new_retract_length));
    dyn_config.set_key_value("old_retract_length_toolchange", new ConfigOptionFloat(old_retract_length_toolchange));
    dyn_config.set_key_value("new_retract_length_toolchange", new ConfigOptionFloat(new_retract_length_toolchange));
    dyn_config.set_key_value("old_filament_temp", new ConfigOptionInt(old_filament_temp));
    dyn_config.set_key_value("new_filament_temp", new ConfigOptionInt(new_filament_temp));
    dyn_config.set_key_value("x_after_toolchange", new ConfigOptionFloat(nozzle_pos(0)));
    dyn_config.set_key_value("y_after_toolchange", new ConfigOptionFloat(nozzle_pos(1)));
    dyn_config.set_key_value("z_after_toolchange", new ConfigOptionFloat(nozzle_pos(2)));
    dyn_config.set_key_value("first_flush_volume", new ConfigOptionFloat(wipe_length / 2.f));
    dyn_config.set_key_value("second_flush_volume", new ConfigOptionFloat(wipe_length / 2.f));
    dyn_config.set_key_value("old_filament_e_feedrate", new ConfigOptionInt(old_filament_e_feedrate));
    dyn_config.set_key_value("new_filament_e_feedrate", new ConfigOptionInt(new_filament_e_feedrate));
    dyn_config.set_key_value("travel_point_1_x", new ConfigOptionFloat(float(travel_point_1.x())));
    dyn_config.set_key_value("travel_point_1_y", new ConfigOptionFloat(float(travel_point_1.y())));
    dyn_config.set_key_value("travel_point_2_x", new ConfigOptionFloat(float(travel_point_2.x())));
    dyn_config.set_key_value("travel_point_2_y", new ConfigOptionFloat(float(travel_point_2.y())));
    dyn_config.set_key_value("travel_point_3_x", new ConfigOptionFloat(float(travel_point_3.x())));
    dyn_config.set_key_value("travel_point_3_y", new ConfigOptionFloat(float(travel_point_3.y())));

    dyn_config.set_key_value("flush_length", new ConfigOptionFloat(wipe_length));

    int flush_count = std::min(g_max_flush_count, (int)std::round(wipe_volume / g_purge_volume_one_time));
    float flush_unit = wipe_length / flush_count;
    int flush_idx = 0;
    for (; flush_idx < flush_count; flush_idx++) {
        char key_value[64] = { 0 };
        snprintf(key_value, sizeof(key_value), "flush_length_%d", flush_idx + 1);
        dyn_config.set_key_value(key_value, new ConfigOptionFloat(flush_unit));
    }

    for (; flush_idx < g_max_flush_count; flush_idx++) {
        char key_value[64] = { 0 };
        snprintf(key_value, sizeof(key_value), "flush_length_%d", flush_idx + 1);
        dyn_config.set_key_value(key_value, new ConfigOptionFloat(0.f));
    }

    // Process the custom change_filament_gcode.
    const std::string& change_filament_gcode = m_config.change_filament_gcode.value;
    std::string toolchange_gcode_parsed;
    //Orca: Ignore change_filament_gcode if is the first call for a tool change and manual_filament_change is enabled
    if (!change_filament_gcode.empty() && !(m_config.manual_filament_change.value && m_toolchange_count == 1)) {
        dyn_config.set_key_value("toolchange_z", new ConfigOptionFloat(print_z));

        toolchange_gcode_parsed = placeholder_parser_process("change_filament_gcode", change_filament_gcode, extruder_id, &dyn_config);
        check_add_eol(toolchange_gcode_parsed);
        gcode += toolchange_gcode_parsed;

        //BBS
        {
            //BBS: gcode writer doesn't know where the extruder is and whether fan speed is changed after inserting tool change gcode
            //Set this flag so that normal lift will be used the first time after tool change.
            gcode += ";_FORCE_RESUME_FAN_SPEED\n";
            m_writer.set_current_position_clear(false);
            //BBS: check whether custom gcode changes the z position. Update if changed
            double temp_z_after_tool_change;
            if (GCodeProcessor::get_last_z_from_gcode(toolchange_gcode_parsed, temp_z_after_tool_change)) {
                Vec3d pos = m_writer.get_position();
                pos(2) = temp_z_after_tool_change;
                m_writer.set_position(pos);
            }
        }
    }

    // BBS. Reset old extruder E-value.
    // Keep retract length because Custom GCode will guarantee retract length be the same as toolchange
    if (m_config.single_extruder_multi_material) {
        m_writer.reset_e();
    }

    // We inform the writer about what is happening, but we may not use the resulting gcode.
    std::string toolchange_command = m_writer.toolchange(extruder_id);
    if (! custom_gcode_changes_tool(toolchange_gcode_parsed, m_writer.toolchange_prefix(), extruder_id))
        gcode += toolchange_command;
    else {
        // user provided his own toolchange gcode, no need to do anything
    }

    // Set the temperature if the wipe tower didn't (not needed for non-single extruder MM)
    if (m_config.single_extruder_multi_material && !m_config.enable_prime_tower) {
        int temp = (m_layer_index <= 0 ? m_config.nozzle_temperature_initial_layer.get_at(extruder_id) :
                                         m_config.nozzle_temperature.get_at(extruder_id));

        gcode += m_writer.set_temperature(temp, false);
    }

    this->placeholder_parser().set("current_extruder", extruder_id);
    this->placeholder_parser().set("retraction_distance_when_cut", m_config.retraction_distances_when_cut.get_at(extruder_id));
    this->placeholder_parser().set("long_retraction_when_cut", m_config.long_retractions_when_cut.get_at(extruder_id));

    // Append the filament start G-code.
    const std::string &filament_start_gcode = m_config.filament_start_gcode.get_at(extruder_id);
    if (! filament_start_gcode.empty()) {
        // Process the filament_start_gcode for the new filament.
        DynamicConfig config;
        config.set_key_value("layer_num", new ConfigOptionInt(m_layer_index));
        config.set_key_value("layer_z", new ConfigOptionFloat(this->writer().get_position().z() - m_config.z_offset.value));
        config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
        config.set_key_value("filament_extruder_id", new ConfigOptionInt(int(extruder_id)));
        gcode += this->placeholder_parser_process("filament_start_gcode", filament_start_gcode, extruder_id, &config);
        check_add_eol(gcode);
    }
    // Set the new extruder to the operating temperature.
    if (m_ooze_prevention.enable)
        gcode += m_ooze_prevention.post_toolchange(*this);

    if (m_config.enable_pressure_advance.get_at(extruder_id)) {
        gcode += m_writer.set_pressure_advance(m_config.pressure_advance.get_at(extruder_id));
    }
    //Orca: tool changer or IDEX's firmware may change Z position, so we set it to unknown/undefined
    m_last_pos_defined = false;

    if (m_config.use_extruder_rotation_volume.value) {
        gcode += m_writer.add_rotation_volume(extruder_id, m_config.extruder_rotation_volume.get_at(extruder_id));
        if (m_config.use_active_pellet_feeding.value) {
            gcode += m_writer.add_rotation_volume(m_config.active_feeder_motor_name.get_at(extruder_id),
                m_config.mixing_stepper_rotation_volume.get_at(extruder_id));
        }
    }

    return gcode;
}

inline std::string polygon_to_string(const Polygon &polygon, Print *print, bool is_print_space = false) {
    std::ostringstream gcode;
    gcode << "[";
    for (const Point &p : polygon.points) {
        const auto v = is_print_space ? Vec2d(p.x(), p.y()) : print->translate_to_print_space(p);
        gcode << "[" << v.x() << "," << v.y() << "],";
    }
    const auto first_v = is_print_space ? Vec2d(polygon.points.front().x(), polygon.points.front().y())
                                        : print->translate_to_print_space(polygon.points.front());
    gcode << "[" << first_v.x() << "," << first_v.y() << "]";
    gcode << "]";
    return gcode.str();
}
// this function iterator PrintObject and assign a seqential id to each object.
// this id is used to generate unique object id for each object.
std::string GCode::set_object_info(Print *print) {
    const auto gflavor = print->config().gcode_flavor.value;
    if (gflavor != gcfKlipper && gflavor != gcfMarlinLegacy && gflavor != gcfMarlinFirmware && gflavor != gcfRepRapFirmware)
        return "";
    std::ostringstream gcode;
    size_t object_id = 0;
    {
        size_t unique_id = 0;
        for (PrintObject* object : print->objects()) {
            object->set_id(object_id++);
            size_t inst_id = 0;
            for (PrintInstance& inst : object->instances()) {
                inst.unique_id = unique_id++;
                inst.id        = inst_id++;
                auto bbox      = inst.get_bounding_box();
                auto center    = print->translate_to_print_space(Vec2d(bbox.center().x(), bbox.center().y()));
                auto inst_name = get_instance_name(object, inst);
                if (gflavor == gcfKlipper) {
                    gcode << "EXCLUDE_OBJECT_DEFINE NAME=" << inst_name << " CENTER=" << center.x() << "," << center.y()
                          << " POLYGON=" << polygon_to_string(inst.get_convex_hull_2d(), print) << "\n";
                } else if (gflavor == gcfMarlinLegacy || gflavor == gcfMarlinFirmware || gflavor == gcfRepRapFirmware) {
                    gcode << "M486 S" << std::to_string(inst.unique_id);
                    if (gflavor == gcfRepRapFirmware)
                        gcode << " A"
                              << "\"" << inst_name << "\"";
                    else
                        gcode << "\nM486 A" << inst_name;
                    gcode << "\nM486 S-1\n";
                }
            }
        }
    }

    return gcode.str();
}

// convert a model-space scaled point into G-code coordinates
Vec2d GCode::point_to_gcode(const Point &point) const
{
    Vec2d extruder_offset = EXTRUDER_CONFIG(extruder_offset);
    return unscale(point) + m_origin - extruder_offset;
}

// convert a model-space scaled point into G-code coordinates
Point GCode::gcode_to_point(const Vec2d &point) const
{
    Vec2d pt = point - m_origin;
    if (const Extruder *extruder = m_writer.extruder(); extruder)
        // This function may be called at the very start from toolchange G-code when the extruder is not assigned yet.
        pt += m_config.extruder_offset.get_at(extruder->id());
    return scaled<coord_t>(pt);
        
}

Vec2d GCode::point_to_gcode_quantized(const Point& point) const
{
    Vec2d p = this->point_to_gcode(point);
    return { GCodeFormatter::quantize_xyzf(p.x()), GCodeFormatter::quantize_xyzf(p.y()) };
}


// Goes through by_region std::vector and returns reference to a subvector of entities, that are to be printed
// during infill/perimeter wiping, or normally (depends on wiping_entities parameter)
// Fills in by_region_per_copy_cache and returns its reference.
const std::vector<GCode::ObjectByExtruder::Island::Region>& GCode::ObjectByExtruder::Island::by_region_per_copy(std::vector<Region> &by_region_per_copy_cache, unsigned int copy, unsigned int extruder, bool wiping_entities) const
{
    bool has_overrides = false;
    for (const auto& reg : by_region)
        if (! reg.infills_overrides.empty() || ! reg.perimeters_overrides.empty()) {
            has_overrides = true;
            break;
        }

    // Data is cleared, but the memory is not.
    by_region_per_copy_cache.clear();

    if (! has_overrides)
        // Simple case. No need to copy the regions.
        return wiping_entities ? by_region_per_copy_cache : this->by_region;

    // Complex case. Some of the extrusions of some object instances are to be printed first - those are the wiping extrusions.
    // Some of the extrusions of some object instances are printed later - those are the clean print extrusions.
    // Filter out the extrusions based on the infill_overrides / perimeter_overrides:

    for (const auto& reg : by_region) {
        by_region_per_copy_cache.emplace_back(); // creates a region in the newly created Island

        // Now we are going to iterate through perimeters and infills and pick ones that are supposed to be printed
        // References are used so that we don't have to repeat the same code
        for (int iter = 0; iter < 2; ++iter) {
            const ExtrusionEntitiesPtr&										entities    = (iter ? reg.infills : reg.perimeters);
            ExtrusionEntitiesPtr&   										target_eec  = (iter ? by_region_per_copy_cache.back().infills : by_region_per_copy_cache.back().perimeters);
            const std::vector<const WipingExtrusions::ExtruderPerCopy*>& 	overrides   = (iter ? reg.infills_overrides : reg.perimeters_overrides);

            // Now the most important thing - which extrusion should we print.
            // See function ToolOrdering::get_extruder_overrides for details about the negative numbers hack.
            if (wiping_entities) {
                // Apply overrides for this region.
                for (unsigned int i = 0; i < overrides.size(); ++ i) {
                    const WipingExtrusions::ExtruderPerCopy *this_override = overrides[i];
                    // This copy (aka object instance) should be printed with this extruder, which overrides the default one.
                    if (this_override != nullptr && (*this_override)[copy] == int(extruder))
                        target_eec.emplace_back(entities[i]);
                }
            } else {
                // Apply normal extrusions (non-overrides) for this region.
                unsigned int i = 0;
                for (; i < overrides.size(); ++ i) {
                    const WipingExtrusions::ExtruderPerCopy *this_override = overrides[i];
                    // This copy (aka object instance) should be printed with this extruder, which shall be equal to the default one.
                    if (this_override == nullptr || (*this_override)[copy] == -int(extruder)-1)
                        target_eec.emplace_back(entities[i]);
                }
                for (; i < entities.size(); ++ i)
                    target_eec.emplace_back(entities[i]);
            }
        }
    }
    return by_region_per_copy_cache;
}

// This function takes the eec and appends its entities to either perimeters or infills of this Region (depending on the first parameter)
// It also saves pointer to ExtruderPerCopy struct (for each entity), that holds information about which extruders should be used for which copy.
void GCode::ObjectByExtruder::Island::Region::append(const Type type, const ExtrusionEntityCollection* eec, const WipingExtrusions::ExtruderPerCopy* copies_extruder)
{
    // We are going to manipulate either perimeters or infills, exactly in the same way. Let's create pointers to the proper structure to not repeat ourselves:
    ExtrusionEntitiesPtr*									perimeters_or_infills;
    std::vector<const WipingExtrusions::ExtruderPerCopy*>* 	perimeters_or_infills_overrides;

    switch (type) {
    case PERIMETERS:
        perimeters_or_infills 			= &perimeters;
        perimeters_or_infills_overrides = &perimeters_overrides;
        break;
    case INFILL:
        perimeters_or_infills 			= &infills;
        perimeters_or_infills_overrides = &infills_overrides;
        break;
    default:
    	throw Slic3r::InvalidArgument("Unknown parameter!");
    }

    // First we append the entities, there are eec->entities.size() of them:
    size_t old_size = perimeters_or_infills->size();
    size_t new_size = old_size + (eec->can_sort() ? eec->entities.size() : 1);
    perimeters_or_infills->reserve(new_size);
    if (eec->can_sort()) {
        for (auto* ee : eec->entities)
            perimeters_or_infills->emplace_back(ee);
    } else
        perimeters_or_infills->emplace_back(const_cast<ExtrusionEntityCollection*>(eec));

    if (copies_extruder != nullptr) {
        // Don't reallocate overrides if not needed.
        // Missing overrides are implicitely considered non-overridden.
        perimeters_or_infills_overrides->reserve(new_size);
        perimeters_or_infills_overrides->resize(old_size, nullptr);
        perimeters_or_infills_overrides->resize(new_size, copies_extruder);
    }
}


// Index into std::vector<LayerToPrint>, which contains Object and Support layers for the current print_z, collected for
// a single object, or for possibly multiple objects with multiple instances.


} // namespace Slic3r
