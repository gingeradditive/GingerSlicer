#ifndef slic3r_FillBase_hpp_
#define slic3r_FillBase_hpp_

#include <assert.h>
#include <memory.h>
#include <float.h>
#include <stdint.h>
#include <stdexcept>

#include <type_traits>

#include "../libslic3r.h"
#include "../BoundingBox.hpp"
#include "../Exception.hpp"
#include "../Utils.hpp"
#include "../ExPolygon.hpp"
//BBS: necessary header for new function
#include "../PrintConfig.hpp"
#include "../Flow.hpp"
#include "../ExtrusionEntity.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../ShortestPath.hpp"

namespace Slic3r {

class Surface;
enum InfillPattern : int;

namespace FillAdaptive {
    struct Octree;
};

// Infill shall never fail, therefore the error is classified as RuntimeError, not SlicingError.
class InfillFailedException : public Slic3r::RuntimeError {
public:
    InfillFailedException() : Slic3r::RuntimeError("Infill failed") {}
};

struct LockRegionParam
{
    LockRegionParam() {}
    std::map<float, ExPolygons> skin_density_params;
    std::map<float, ExPolygons> skeleton_density_params;
    std::map<Flow, ExPolygons>  skin_flow_params;
    std::map<Flow, ExPolygons>  skeleton_flow_params;
};

struct FillParams
{
    bool        full_infill() const { return density > 0.9999f; }
    // Don't connect the fill lines around the inner perimeter.
    bool        dont_connect() const { return anchor_length_max < 0.05f; }

    // Fill density, fraction in <0, 1>
    float       density 		{ 0.f };
    int   multiline{1};
    // Connect infill lines along the inner wall into a single continuous path (Cura-style).
    bool        connect_polygons { false };
    // Ginger single-path: this connect_infill call produces INTERMEDIATE rows for the multiline
    // pipeline (connect-before-multiply dilates and re-closes them afterwards), not the final
    // emitted path. The Euler connector then keeps the plain minimize-the-trail-count objective
    // and skips defect sliding / mouth stitching; for a FINAL emission it instead prefers a few
    // CLOSED loops (free seam at G-code export) over one open trail with fixed ends.
    bool        multiline_intermediate { false };
    // Ginger single-path: guarantee the wall-hugging lining on the FINAL emission - among
    // equal-cost contour phases prefer the one covering the most wall (set by lightning, whose
    // demand-driven trees would otherwise drop the lining on low-demand layers).
    bool        sparse_wall_lining     { false };
    // Ginger continuous_path_infill_ring_always: the lining is a SECOND WALL, so it has to be on every
    // layer or the inner surface bands where it is missing. The tie-break above cannot deliver that
    // on its own - a demand-driven tree leaves whole bands of layers with no fill line at all
    // (stool: 366 layers of 527), and with nothing to connect the connector emits nothing. There
    // the ring is laid down on its own, along the same boundary the lining would have walked.
    bool        ring_always            { false };
    // Ginger single-path (2026-09-01, Davide): ISTERESI FRA LAYER. La copertura del contorno e'
    // una delle due meta' complementari e il costo fra le due e' quasi pari: basta che il reticolo
    // perda una corda dall'altra parte del pezzo perche' la meta' piu' economica si ribalti, e il
    // cordolo salti da un muro all'altro dell'appendice - il layer sopra ci stampa sul vuoto.
    // Nessun criterio geometrico locale puo' evitarlo (provati ancora di parita' e lato fisso: la
    // fase si propaga lungo tutto l'anello), quindi serve sapere cosa ha coperto il layer sotto.
    // Qui ci sono le sue polilinee di sparse; il solver preferisce, a pari costo, la selezione che
    // le ricalca. Popolato solo con connect_infill, che per questo riempie i layer in fila.
    const Polylines *prev_cover     { nullptr };
    // Ginger surface_start_at_wall: a concentric / spiral solid surface is emitted outside-in in a fixed
    // order (gap fill included), so it starts at the wall instead of at the island centre.
    bool        start_at_wall          { false };

    // Length of an infill anchor along the perimeter.
    // 1000mm is roughly the maximum length line that fits into a 32bit coord_t.
    float       anchor_length       { 1000.f };
    float       anchor_length_max   { 1000.f };

    // G-code resolution.
    double      resolution          { 0.0125 };

    // Don't adjust spacing to fill the space evenly.
    bool        dont_adjust 	{ true };

    // Monotonic infill - strictly left to right for better surface quality of top infills.
    bool 		monotonic		{ false };

    // For Honeycomb.
    // we were requested to complete each loop;
    // in this case we don't try to make more continuous paths
    bool        complete 		{ false };

    // For Concentric infill, to switch between Classic and Arachne.
    bool        use_arachne{ false };
    // Layer height for Concentric infill with Arachne.
    coordf_t    layer_height    { 0.f };

    // For Lateral lattice
    coordf_t    lateral_lattice_angle_1    { 0.f };
    coordf_t    lateral_lattice_angle_2    { 0.f };
    InfillPattern pattern{ ipRectilinear };

    // For Lateral Honeycomb
    float       infill_overhang_angle    { 60 };

    // BBS
    Flow            flow;
    ExtrusionRole   extrusion_role{ ExtrusionRole(0) };
    bool            using_internal_flow{ false };
    //BBS: only used for new top surface pattern
    float           no_extrusion_overlap{ 0.0 };
    const           PrintRegionConfig* config{ nullptr };
    bool            dont_sort{ false }; // do not sort the lines, just simply connect them
    bool            can_reverse{true};

    float           horiz_move{0.0}; //move infill to get cross zag pattern
    bool            symmetric_infill_y_axis{false};
    coord_t         symmetric_y_axis{0};
    bool            locked_zag{false};
    float           infill_lock_depth{0.0};
    float           skin_infill_depth{0.0};
};
static_assert(IsTriviallyCopyable<FillParams>::value, "FillParams class is not POD (and it should be - see constructor).");

class Fill
{
public:
    // Index of the layer.
    size_t      layer_id;
    // Z coordinate of the top print surface, in unscaled coordinates
    coordf_t    z;
    // in unscaled coordinates
    coordf_t    spacing;
    // infill / perimeter overlap, in unscaled coordinates
    coordf_t    overlap;
    // in radians, ccw, 0 = East
    float       angle;
    // Orca: is_using_template_angle
    bool        is_using_template_angle{false};
    // In scaled coordinates. Maximum lenght of a perimeter segment connecting two infill lines.
    // Used by the FillRectilinear2, FillGrid2, FillTriangles, FillStars and FillCubic.
    // If left to zero, the links will not be limited.
    coord_t     link_max_length;
    // In scaled coordinates. Used by the concentric infill pattern to clip the loops to create extrusion paths.
    coord_t     loop_clipping;
    // In scaled coordinates. Bounding box of the 2D projection of the object.
    BoundingBox bounding_box;

    // Octree builds on mesh for usage in the adaptive cubic infill
    FillAdaptive::Octree* adapt_fill_octree = nullptr;

    // PrintConfig and PrintObjectConfig are used by infills that use Arachne (Concentric and FillEnsuring).
    // Orca: also used by gap fill function.
    const PrintConfig       *print_config        = nullptr;
    const PrintObjectConfig *print_object_config = nullptr;

    // BBS: all no overlap expolygons in same layer
    ExPolygons  no_overlap_expolygons;

    static float infill_anchor;
    static float infill_anchor_max;

public:
    virtual ~Fill() {}
    virtual Fill* clone() const = 0;

    static Fill* new_from_type(const InfillPattern type);
    static Fill* new_from_type(const std::string &type);
    static bool  use_bridge_flow(const InfillPattern type);

    void         set_bounding_box(const Slic3r::BoundingBox &bbox) { bounding_box = bbox; }
    BoundingBox  extended_object_bounding_box() const;
    // Use bridge flow for the fill?
    virtual bool use_bridge_flow() const { return false; }

    // Do not sort the fill lines to optimize the print head path?
    virtual bool no_sort() const { return false; }

    // Ginger single-path: whether a connected fill (params.connect_polygons) may drop no_sort so the
    // G-code chainer can reorder the surface's paths by proximity and enter them from either end.
    // True for the monotonic fillers: with connect_polygons a surface is one continuous serpentine
    // (or a few chunks) whose reversal is still monotonic, and keeping no_sort would force entry at
    // the fixed first end - up to a full region-length approach travel. False by default; concentric
    // keeps its outer-to-inner ring order.
    virtual bool reversible_when_connected() const { return false; }

    virtual bool is_self_crossing() = 0;

    // Return true if infill has a consistent pattern between layers.
    virtual bool has_consistent_pattern() const { return false; }

    // Perform the fill.
    virtual Polylines fill_surface(const Surface *surface, const FillParams &params);
    virtual ThickPolylines fill_surface_arachne(const Surface* surface, const FillParams& params);
    virtual void set_lock_region_param(const LockRegionParam &lock_param){};
    // BBS: this method is used to fill the ExtrusionEntityCollection.
    // It call fill_surface by default
    virtual void fill_surface_extrusion(const Surface *surface, const FillParams &params, ExtrusionEntitiesPtr &out);

protected:
    Fill() :
        layer_id(size_t(-1)),
        z(0.),
        spacing(0.),
        // Infill / perimeter overlap.
        overlap(0.),
        // Initial angle is undefined.
        angle(FLT_MAX),
        link_max_length(0),
        loop_clipping(0),
        // The initial bounding box is empty, therefore undefined.
        bounding_box(Point(0, 0), Point(-1, -1))
        {}

    // The expolygon may be modified by the method to avoid a copy.
    virtual void    _fill_surface_single(
        const FillParams                & /* params */,
        unsigned int                      /* thickness_layers */,
        const std::pair<float, Point>   & /* direction */,
        ExPolygon                         /* expolygon */,
        Polylines                       & /* polylines_out */) {}

    // Used for concentric infill to generate ThickPolylines using Arachne.
    virtual void _fill_surface_single(const FillParams& params,
        unsigned int                   thickness_layers,
        const std::pair<float, Point>& direction,
        ExPolygon                      expolygon,
        ThickPolylines& thick_polylines_out) {}

    virtual float _layer_angle(size_t idx) const { return is_using_template_angle ? 0.f : (idx & 1) ? float(M_PI/2.) : 0.f; }

    virtual std::pair<float, Point> _infill_direction(const Surface *surface) const;
    
    // Orca: Dedicated function to calculate gap fill lines for the provided surface, according to the print object parameters
    // and append them to the out ExtrusionEntityCollection.
    void _create_gap_fill(const Surface* surface, const FillParams& params, ExtrusionEntityCollection* out);

public:
    static void connect_infill(Polylines &&infill_ordered, const ExPolygon &boundary, Polylines &polylines_out, const double spacing, const FillParams &params);
    static void connect_infill(Polylines &&infill_ordered, const Polygons &boundary, const BoundingBox& bbox, Polylines &polylines_out, const double spacing, const FillParams &params);
    static void connect_infill(Polylines &&infill_ordered, const std::vector<const Polygon*> &boundary, const BoundingBox &bbox, Polylines &polylines_out, double spacing, const FillParams &params);

    // Non-static: needs this->z for the single-path debug prints.
    void chain_or_connect_infill(Polylines &&infill_ordered, const ExPolygon &boundary, Polylines &polylines_out, const double spacing, const FillParams &params);
    // Ginger single-path: drops the tiny isolated pieces (extent < 1.5 line widths in both axes) appended to
    // polylines_out from index `from` on. One rule for every way a connected sparse fill can end (connector
    // output, "always ring" contour of a pocket with no tree). Line width = params.flow, or `spacing` (unscaled)
    // where the caller has no flow (sparse lines for the internal-bridge anchoring).
    static void drop_stray_fragments(Polylines &polylines_out, size_t from, const FillParams &params, double spacing);

    static void connect_base_support(Polylines &&infill_ordered, const std::vector<const Polygon*> &boundary_src, const BoundingBox &bbox, Polylines &polylines_out, const double spacing, const FillParams &params);
    static void connect_base_support(Polylines &&infill_ordered, const Polygons &boundary_src, const BoundingBox &bbox, Polylines &polylines_out, const double spacing, const FillParams &params);

    static coord_t  _adjust_solid_spacing(const coord_t width, const coord_t distance);
};
   //Fill  Multiline
   void multiline_fill(Polylines& polylines, const FillParams& params, float spacing);
   // Cura-style single-path infill: splice closed loops (outline walls of a dilated band) into one
   // closed loop with staggered link segments (see FillBase.cpp). When `island` is given, links obey
   // the physical rule instead of any length policy: they must lie inside the island and must not
   // retrace an already extruded line (gap_blocked-style coincidence test); `stagger` must then be
   // the extrusion line width.
   // barrier_only: the island serves only as a barrier (containment of every link: no link across a
   // wall), without the 3-stagger cap on merges, the gorge attach pattern or the no-retrace scan
   // (lightning pockets: the rings ARE the material, links between adjacent rings are short).
   void single_path_splice_loops(Polylines &loops, double max_link_distance, double stagger, const Polygons *island = nullptr, bool barrier_only = false);
   // Z tag for the single-path debug traces ([SPQPICK], [SPDECIDE]...) when the connector is
   // invoked through the static connect_infill() (trapezoidal multiline path).
   void single_path_debug_set_z(double z);
} // namespace Slic3r

#endif // slic3r_FillBase_hpp_
