// Pellet screw start/stop law (Ginger), MVP stage. See PelletScrewLaw.hpp.
#include "PelletScrewLaw.hpp"
#include "../Exception.hpp"

#include <fast_float/fast_float.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <system_error>
#include <utility>

#ifndef SCREWLAW_STANDALONE
#include "../PrintConfig.hpp"
#include <boost/log/trivial.hpp>
#endif

namespace Slic3r {
namespace ScrewLaw {

// ===================================================================================== helpers

double py_sum(const std::vector<double> &xs)
{
    // CPython >= 3.12 builtin sum() over floats: Neumaier's improved Kahan-Babuska summation.
    double f = 0., c = 0.;
    for (double x : xs) {
        double t = f + x;
        if (std::fabs(f) >= std::fabs(x)) c += (f - t) + x;
        else                              c += (x - t) + f;
        f = t;
    }
    if (c != 0. && std::isfinite(c)) f += c;
    return f;
}

double seg_length(const std::vector<Segment> &segs)
{
    std::vector<double> xs; xs.reserve(segs.size());
    for (const Segment &s : segs) xs.push_back(s.L);
    return py_sum(xs);
}

const char *seg_kind_name(SegKind k)
{
    switch (k) {
    case SegKind::Taper:  return "taper";
    case SegKind::Coast:  return "coast";
    case SegKind::Anchor: return "anchor";
    case SegKind::Creep:  return "creep";
    case SegKind::Down:   return "down";
    case SegKind::Acc:    return "acc";
    case SegKind::Tail:   return "tail";
    }
    return "?";
}

const char *run_plan_name(RunPlan p)
{
    switch (p) {
    case RunPlan::Full:         return "full";
    case RunPlan::FastEndTrunc: return "fast_end_trunc";
    case RunPlan::FastTrunc:    return "fast_trunc";
    }
    return "?";
}

static std::string strfmt(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return std::string();
    if (size_t(n) < sizeof(buf)) return std::string(buf, size_t(n));
    std::string out(size_t(n) + 1, '\0');
    va_start(ap, fmt);
    vsnprintf(&out[0], out.size(), fmt, ap);
    va_end(ap);
    out.resize(size_t(n));
    return out;
}

// ===================================================================================== knobs

static double knob_curve(double k0, double k1, double Q, const Knobs &kn)
{
    return std::min(kn.clamp_max, std::max(kn.clamp_min, k0 + k1 * std::log(std::max(Q, 1.0) / kn.q_ref)));
}

double Knobs::k_r(double v, double A, double eta) const
{
    return knob_curve(kr_0, kr_1, eta * A * v, *this) * restart_scale;
}

double Knobs::k_e(double v, double A, double eta, bool wall) const
{
    if (wall && ke_wall_set) {
        double Q = eta * A * v;
        if (ke_wall_q_min > 0.) Q = std::max(Q, ke_wall_q_min);
        if (ke_wall_q_max > 0.) Q = std::min(Q, ke_wall_q_max);
        return knob_curve(ke_wall_0, ke_wall_1, Q, *this) * coast_scale;
    }
    return knob_curve(ke_0, ke_1, eta * A * v, *this) * coast_scale;
}

// ===================================================================================== JSON

using nlohmann::json;

static const json &req_obj(const json &j, const char *key, const std::string &path)
{
    auto it = j.find(key);
    if (it == j.end() || !it->is_object())
        throw Slic3r::RuntimeError("Pellet screw law: section \"" + std::string(key) + "\" missing or not an object in " + path);
    return *it;
}

static double req_num(const json &sec, const char *sec_name, const char *key, const std::string &path)
{
    auto it = sec.find(key);
    if (it == sec.end())
        throw Slic3r::RuntimeError("Pellet screw law: required key \"" + std::string(sec_name) + "." + key + "\" missing in " + path);
    if (!it->is_number())
        throw Slic3r::RuntimeError("Pellet screw law: key \"" + std::string(sec_name) + "." + key + "\" is not a number in " + path);
    return it->get<double>();
}

static bool req_bool(const json &sec, const char *sec_name, const char *key, const std::string &path)
{
    auto it = sec.find(key);
    if (it == sec.end())
        throw Slic3r::RuntimeError("Pellet screw law: required key \"" + std::string(sec_name) + "." + key + "\" missing in " + path);
    if (!it->is_boolean())
        throw Slic3r::RuntimeError("Pellet screw law: key \"" + std::string(sec_name) + "." + key + "\" is not a boolean in " + path);
    return it->get<bool>();
}

static double opt_num(const json &sec, const char *sec_name, const char *key, double def, bool *found, const std::string &path)
{
    auto it = sec.find(key);
    if (found) *found = it != sec.end();
    if (it == sec.end()) return def;
    if (!it->is_number())
        throw Slic3r::RuntimeError("Pellet screw law: key \"" + std::string(sec_name) + "." + key + "\" is not a number in " + path);
    return it->get<double>();
}

static bool opt_bool(const json &sec, const char *sec_name, const char *key, bool def, bool *found, const std::string &path)
{
    auto it = sec.find(key);
    if (found) *found = it != sec.end();
    if (it == sec.end()) return def;
    if (!it->is_boolean())
        throw Slic3r::RuntimeError("Pellet screw law: key \"" + std::string(sec_name) + "." + key + "\" is not a boolean in " + path);
    return it->get<bool>();
}

static void require(bool ok, const std::string &what, const std::string &path)
{
    if (!ok) throw Slic3r::RuntimeError("Pellet screw law: invalid value: " + what + " in " + path);
}

LawParams LawParams::from_json_file(const std::string &path)
{
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f)
        throw Slic3r::RuntimeError("Pellet screw law: cannot open the law JSON \"" + path + "\" (GINGER_SCREW_LAW)");
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return from_json_text(text, path);
}

LawParams LawParams::from_json_text(const std::string &text, const std::string &path)
{
    json j;
    try {
        j = json::parse(text);
    } catch (const std::exception &e) {
        throw Slic3r::RuntimeError("Pellet screw law: JSON parse error in \"" + path + "\": " + e.what());
    }
    if (!j.is_object())
        throw Slic3r::RuntimeError("Pellet screw law: the root of \"" + path + "\" is not a JSON object");

    LawParams lp;
    lp.path = path;
    if (auto it = j.find("version"); it != j.end() && it->is_string()) lp.version = it->get<std::string>();

    // ---- machine
    const json &m = req_obj(j, "machine", path);
    MachineParams &mp = lp.mach;
    mp.eta                 = req_num(m, "machine", "eta", path);
    mp.q_max               = req_num(m, "machine", "q_max", path);
    mp.icv                 = req_num(m, "machine", "icv", path);
    mp.icv_frac            = req_num(m, "machine", "icv_frac", path);
    mp.l_stand             = req_num(m, "machine", "l_stand", path);
    mp.print_acc           = req_num(m, "machine", "print_acc", path);
    mp.e_acc               = req_num(m, "machine", "e_acc", path);
    mp.end_dt              = req_num(m, "machine", "end_dt", path);
    mp.dt_coast            = req_num(m, "machine", "dt_coast", path);
    mp.pause_s             = req_num(m, "machine", "pause_s", path);
    mp.end_from_state      = req_bool(m, "machine", "end_from_state", path);
    mp.stop_travel_mm      = req_num(m, "machine", "stop_travel_mm", path);
    mp.stop_travel_counts_z = opt_bool(m, "machine", "stop_travel_counts_z", mp.stop_travel_counts_z, nullptr, path);
    mp.first_stop_s        = req_num(m, "machine", "first_stop_s", path);
    mp.pause_assumed_s     = opt_num(m, "machine", "pause_assumed_s", mp.pause_assumed_s, nullptr, path);
    mp.sim_dt              = req_num(m, "machine", "sim_dt", path);
    mp.z_max_v             = req_num(m, "machine", "z_max_v", path);
    mp.z_max_a             = req_num(m, "machine", "z_max_a", path);
    mp.travel_acc_default  = req_num(m, "machine", "travel_acc_default", path);
    mp.max_extrude_only_e  = req_num(m, "machine", "max_extrude_only_e", path);
    mp.max_cross_section   = req_num(m, "machine", "max_cross_section", path);
    mp.tail_speed_tol      = req_num(m, "machine", "tail_speed_tol", path);
    mp.end_taper_n0_margin = req_num(m, "machine", "end_taper_n0_margin", path);
    {
        auto it = m.find("end_taper_mults");
        if (it == m.end())
            throw Slic3r::RuntimeError("Pellet screw law: required key \"machine.end_taper_mults\" missing in " + path);
        if (!it->is_array() || it->empty())
            throw Slic3r::RuntimeError("Pellet screw law: \"machine.end_taper_mults\" must be a non-empty array in " + path);
        mp.end_taper_mults.clear();
        for (const json &x : *it) {
            if (!x.is_number())
                throw Slic3r::RuntimeError("Pellet screw law: \"machine.end_taper_mults\" must contain numbers in " + path);
            mp.end_taper_mults.push_back(x.get<double>());
        }
    }

    // ---- model
    const json &mo = req_obj(j, "model", path);
    ModelParams &p = lp.model;
    p.k100  = req_num(mo, "model", "k100", path);
    p.n     = req_num(mo, "model", "n", path);
    p.r100  = req_num(mo, "model", "r100", path);
    p.tau_f = req_num(mo, "model", "tau_f", path);
    p.k2    = req_num(mo, "model", "k2", path);
    p.n2    = req_num(mo, "model", "n2", path);
    p.tau2  = req_num(mo, "model", "tau2", path);
    p.lam   = req_num(mo, "model", "lam", path);

    // ---- coef
    const json &co = req_obj(j, "coef", path);
    LawCoef &c = lp.coef;
    c.c_f     = req_num(co, "coef", "c_f", path);
    c.c_s     = req_num(co, "coef", "c_s", path);
    c.x_e     = req_num(co, "coef", "x_e", path);
    c.c_v     = req_num(co, "coef", "c_v", path);
    c.L_B     = req_num(co, "coef", "L_B", path);
    c.a_0     = req_num(co, "coef", "a_0", path);
    c.a_e     = req_num(co, "coef", "a_e", path);
    c.c_b     = req_num(co, "coef", "c_b", path);
    c.q_0     = req_num(co, "coef", "q_0", path);
    c.c_L     = req_num(co, "coef", "c_L", path);
    c.c_g     = req_num(co, "coef", "c_g", path);
    c.T_t     = req_num(co, "coef", "T_t", path);
    c.v_floor = req_num(co, "coef", "v_floor", path);
    c.T_cmax  = req_num(co, "coef", "T_cmax", path);
    {   // law_general keys (optional: missing = off = law_tuned)
        bool fk[7] = { false, false, false, false, false, false, false };
        c.anchor_cap_A    = opt_num(co, "coef", "anchor_cap_A", 0., &fk[0], path);
        c.anchor_max_cmd  = opt_num(co, "coef", "anchor_max_cmd", 0., &fk[1], path);
        c.creep_cap_A     = opt_num(co, "coef", "creep_cap_A", 0., &fk[2], path);
        c.fit_total       = opt_bool(co, "coef", "fit_total", false, &fk[3], path);
        c.coast_floor_rel = opt_num(co, "coef", "coast_floor_rel", 0., &fk[4], path);
        c.end_coarse_v    = opt_num(co, "coef", "end_coarse_v", 0., &fk[5], path);
        c.end_seg_min     = opt_num(co, "coef", "end_seg_min", 0., &fk[6], path);
        c.general = fk[0] || fk[1] || fk[2] || fk[3] || fk[4] || fk[5] || fk[6];
    }

    // ---- knobs (the ONLY source of the knobs)
    const json &kn = req_obj(j, "knobs", path);
    Knobs &k = lp.knobs;
    k.kr_0      = req_num(kn, "knobs", "kr_0", path);
    k.kr_1      = req_num(kn, "knobs", "kr_1", path);
    k.ke_0      = req_num(kn, "knobs", "ke_0", path);
    k.ke_1      = req_num(kn, "knobs", "ke_1", path);
    k.q_ref     = req_num(kn, "knobs", "q_ref", path);
    k.clamp_min = req_num(kn, "knobs", "clamp_min", path);
    k.clamp_max = req_num(kn, "knobs", "clamp_max", path);
    {
        bool f0 = false, f1 = false;
        double w0 = opt_num(kn, "knobs", "ke_wall_0", k.ke_wall_0, &f0, path);
        double w1 = opt_num(kn, "knobs", "ke_wall_1", k.ke_wall_1, &f1, path);
        if (f0 != f1)
            throw Slic3r::RuntimeError("Pellet screw law: \"knobs.ke_wall_0\" and \"knobs.ke_wall_1\" must be given together in " + path);
        if (f0) { k.ke_wall_0 = w0; k.ke_wall_1 = w1; }
        k.ke_wall_set = f0;
        k.ke_wall_q_min = opt_num(kn, "knobs", "ke_wall_q_min", 0., nullptr, path);
        k.ke_wall_q_max = opt_num(kn, "knobs", "ke_wall_q_max", 0., nullptr, path);
        if (k.ke_wall_q_min < 0. || k.ke_wall_q_max < 0. || (k.ke_wall_q_min > 0. && k.ke_wall_q_max > 0. && k.ke_wall_q_min > k.ke_wall_q_max))
            throw Slic3r::RuntimeError("Pellet screw law: \"knobs.ke_wall_q_min / ke_wall_q_max\" must be >= 0 (0 = off) and min <= max in " + path);
    }

    // ---- short runs
    const json &sr = req_obj(j, "short_runs", path);
    {
        auto it = sr.find("policy");
        if (it == sr.end())
            throw Slic3r::RuntimeError("Pellet screw law: required key \"short_runs.policy\" missing in " + path);
        if (!it->is_string() || it->get<std::string>() != "B")
            throw Slic3r::RuntimeError("Pellet screw law: \"short_runs.policy\" must be \"B\" (the only policy of the MVP) in " + path);
        lp.short_runs.policy    = ShortPolicy::B;
        lp.short_runs.k_r_trunc = opt_num(sr, "short_runs", "k_r_trunc", -1., nullptr, path);
    }

    // ---- stop (optional section, with optional per-object overrides)
    auto stop_keys = [](StopParams &st) {
        return std::vector<std::pair<const char *, double *>> {
            { "reverse_mm3", &st.reverse_mm3 }, { "reverse_time_s", &st.reverse_time_s }, { "exit_mm", &st.exit_mm },
            { "exit_hop_mm", &st.exit_hop_mm }, { "exit_speed_mm_s", &st.exit_speed_mm_s }, { "strappo_deg", &st.strappo_deg },
            { "strappo_press_mm", &st.strappo_press_mm }, { "strappo_y_sep_mm", &st.strappo_y_sep_mm },
            { "strappo_y_max_mm", &st.strappo_y_max_mm }, { "strappo_flat_mm", &st.strappo_flat_mm },
            { "strappo_speed_mm_s", &st.strappo_speed_mm_s }, { "strappo_chord_mm", &st.strappo_chord_mm },
            { "strappo_lift_speed_mm_s", &st.strappo_lift_speed_mm_s }, { "strappo_helix_r_max_mm", &st.strappo_helix_r_max_mm },
            { "strappo_face_r_mm", &st.strappo_face_r_mm }, { "strappo_min_radius_mm", &st.strappo_min_radius_mm },
            { "strappo_loop_close_mm", &st.strappo_loop_close_mm }, { "strappo_v_sep_min_mm_s", &st.strappo_v_sep_min_mm_s },
            { "strappo_lift_at_sep", &st.strappo_lift_at_sep }, { "strappo_lift_t_s", &st.strappo_lift_t_s },
            { "strappo_lift_vz_mm_s", &st.strappo_lift_vz_mm_s }, { "strappo_reverse_mm3", &st.strappo_reverse_mm3 },
            { "strappo_lift_vertical", &st.strappo_lift_vertical }, { "ease_t_s", &st.ease_t_s }, { "ease_vz_mm_s", &st.ease_vz_mm_s },
            { "ease_piece_s", &st.ease_piece_s } };
    };
    if (auto it = j.find("stop"); it != j.end()) {
        if (!it->is_object())
            throw Slic3r::RuntimeError("Pellet screw law: section \"stop\" is not an object in " + path);
        for (auto &kv : stop_keys(lp.stop)) *kv.second = opt_num(*it, "stop", kv.first, *kv.second, nullptr, path);
        if (auto ov = it->find("object_overrides"); ov != it->end()) {
            if (!ov->is_object())
                throw Slic3r::RuntimeError("Pellet screw law: \"stop.object_overrides\" is not an object in " + path);
            for (auto o = ov->begin(); o != ov->end(); ++o) {
                if (!o->is_object() || o.key().empty())
                    throw Slic3r::RuntimeError("Pellet screw law: \"stop.object_overrides." + o.key() + "\" is not an object in " + path);
                StopParams st = lp.stop;
                const std::string sec = "stop.object_overrides." + o.key();
                for (auto &kv : stop_keys(st)) *kv.second = opt_num(*o, sec.c_str(), kv.first, *kv.second, nullptr, path);
                lp.stop_by_object.emplace_back(o.key(), st);
            }
        }
    }

    // ---- sanity
    require(mp.eta > 0. && mp.eta <= 1.5, "machine.eta", path);
    require(mp.q_max > 0., "machine.q_max", path);
    require(mp.icv > 0. && mp.icv_frac > 0., "machine.icv / icv_frac", path);
    require(mp.l_stand > 0., "machine.l_stand", path);
    require(mp.print_acc > 0., "machine.print_acc", path);
    require(mp.end_dt > 0. && mp.dt_coast > 0. && mp.sim_dt > 0., "machine.end_dt / dt_coast / sim_dt", path);
    require(mp.end_taper_n0_margin > 0., "machine.end_taper_n0_margin", path);
    for (double x : mp.end_taper_mults) require(x > 0., "machine.end_taper_mults", path);
    require(p.k100 > 0. && p.n > 0. && p.r100 > 0. && p.k2 > 0. && p.n2 > 0. && p.tau2 > 0. && p.tau_f >= 0. && p.lam >= 0. && p.lam < 1.,
            "model", path);
    require(c.T_t > 0. && c.v_floor > 0. && c.T_cmax > 0., "coef.T_t / v_floor / T_cmax", path);
    require(c.anchor_cap_A >= 0. && c.creep_cap_A >= 0. && (c.creep_cap_A == 0. || c.creep_cap_A >= 1.),
            "coef.anchor_cap_A / creep_cap_A (>= 0; creep_cap_A 0 = off or >= 1)", path);
    require(c.anchor_max_cmd >= 0. && c.anchor_max_cmd <= mp.max_extrude_only_e,
            "coef.anchor_max_cmd (0 = off, <= machine.max_extrude_only_e)", path);
    require(c.coast_floor_rel >= 0. && c.coast_floor_rel <= 1., "coef.coast_floor_rel (0 = off, <= 1)", path);
    require(c.end_coarse_v >= 0. && (c.end_coarse_v == 0. || c.end_seg_min >= mp.l_stand),
            "coef.end_coarse_v / end_seg_min (end_seg_min >= machine.l_stand when end_coarse_v > 0)", path);
    require(k.q_ref > 0. && k.clamp_min > 0. && k.clamp_min <= k.clamp_max, "knobs.q_ref / clamp_min / clamp_max", path);
    std::vector<const StopParams *> stops { &lp.stop };
    for (const auto &so : lp.stop_by_object) stops.push_back(&so.second);
    for (const StopParams *pst : stops) {
        const StopParams &st = *pst;
        require(st.reverse_mm3 >= 0. && st.reverse_time_s > 0., "stop.reverse_mm3 / reverse_time_s", path);
        require(st.strappo_reverse_mm3 >= 0. && st.strappo_reverse_mm3 <= mp.max_extrude_only_e,
                "stop.strappo_reverse_mm3 (0 = off, <= machine.max_extrude_only_e)", path);
        require(st.strappo_lift_at_sep == 0. || st.strappo_lift_at_sep == 1., "stop.strappo_lift_at_sep (0 / 1)", path);
        require((st.strappo_lift_vertical == 0. || st.strappo_lift_vertical == 1.) &&
                    !(st.strappo_lift_vertical > 0. && st.strappo_lift_at_sep > 0.),
                "stop.strappo_lift_vertical (0 / 1, not with strappo_lift_at_sep)", path);
        {
            const double T = st.strappo_lift_t_s > 0. ? st.strappo_lift_t_s : st.ease_t_s;
            const double V = st.strappo_lift_vz_mm_s > 0. ? st.strappo_lift_vz_mm_s : st.ease_vz_mm_s;
            const bool own = st.strappo_lift_t_s > 0. || st.strappo_lift_vz_mm_s > 0.;   // the checks of the lift's own ramp
            require((st.strappo_lift_t_s == 0. || st.strappo_lift_t_s >= 0.02) && st.strappo_lift_vz_mm_s >= 0. &&
                        (!own || (V <= mp.z_max_v + 1e-9 && M_PI * V / (2. * T) <= mp.z_max_a * 1.001 && st.ease_piece_s <= T)),
                    "stop.strappo_lift_t_s (0 or >= 0.02) / strappo_lift_vz_mm_s (<= machine.z_max_v; Hann peak pi V / 2T <= "
                    "machine.z_max_a; ease_piece_s <= the lift ramp)", path);
        }
        require(st.exit_mm >= 0. && st.exit_hop_mm >= 0. && st.exit_speed_mm_s > 0.,
                "stop.exit_mm / exit_hop_mm (>= 0) / exit_speed_mm_s (> 0)", path);
        require(st.strappo_deg >= 0. && st.strappo_deg < 60., "stop.strappo_deg (0 = off, < 60)", path);
        require(st.strappo_press_mm >= 0. && st.strappo_press_mm <= 0.3 && st.strappo_y_sep_mm >= 0. && st.strappo_y_max_mm > 0. &&
                st.strappo_flat_mm >= 0. && st.strappo_speed_mm_s > 0. && st.strappo_lift_speed_mm_s >= 0. && st.strappo_helix_r_max_mm >= 0. && st.strappo_chord_mm > 0. && st.strappo_face_r_mm >= 0. &&
                st.strappo_min_radius_mm >= 0. && st.strappo_loop_close_mm > 0. && st.strappo_v_sep_min_mm_s >= 0.,
                "stop.strappo_* (press 0..0.3, y_sep >= 0, y_max / speed / chord / loop_close > 0, flat / face_r / min_radius / v_sep_min >= 0)", path);
        require(st.ease_t_s >= 0.02 && st.ease_vz_mm_s > 0. && st.ease_vz_mm_s <= lp.mach.z_max_v && st.ease_piece_s > 0.001 &&
                st.ease_piece_s <= st.ease_t_s, "stop.ease_t_s (>= 0.02) / ease_vz_mm_s (0..machine.z_max_v) / ease_piece_s", path);
    }
    return lp;
}

// ===================================================================================== model

static double rho_of(const ModelParams &p)
{
    double n = p.n, r = p.r100, q0 = r * 100.0;
    return std::max(0.0, (std::pow(100.0, n) - std::pow(q0, n)) / q0);
}

ModelState steady_state(const ModelParams &p, double Q)
{
    double kp = p.k100 / std::pow(100.0, p.n), kp2 = p.k2 / std::pow(100.0, p.n2);
    ModelState st;
    st.V  = Q > 0 ? kp * std::pow(Q, p.n) : 0.0;
    st.V2 = Q > 0 ? kp2 * std::pow(Q, p.n2) : 0.0;
    st.q  = Q;
    return st;
}

double step(const ModelParams &p, ModelState &st, double qe, double dt)
{
    const double n = p.n, kp = p.k100 / std::pow(100.0, n), rho = rho_of(p), tf = p.tau_f, keep = 1.0 - p.lam;
    const double kp2 = p.k2 / std::pow(100.0, p.n2);
    double V2t = qe > 0 ? kp2 * std::pow(qe, p.n2) : 0.0;
    double V2n = V2t + (st.V2 - V2t) * std::exp(-dt / p.tau2);
    double d2  = std::min(qe, (V2n - st.V2) / dt);
    st.V2 += d2 * dt;
    double qe2 = qe - d2;
    double V   = st.V;
    double Vse = qe > 0 ? kp * std::pow(qe, n) : 0.0;
    if (tf > 0 && V < Vse) {   // FILL: the store is re-pressurised, lam leaks out
        double fill = std::max(0.0, std::min(qe2, (Vse - V) / tf));
        st.V = std::min(Vse, V + keep * fill * dt);
        st.q = qe2 - keep * fill;
        return st.q;
    }
    double S = rho * qe2 + V / kp;
    if (S <= 0) {
        st.q = 0.0;
        return 0.0;
    }
    double q = st.q > 0 ? st.q : (rho > 0 ? S / rho : std::pow(S, 1 / n));
    if (rho == 0)
        q = std::pow(S, 1 / n);
    else {
        for (int it = 0; it < 30; ++it) {
            double qn = std::pow(q, n), f = rho * q + qn - S, d = rho + n * qn / q;
            double q2 = q - f / d;
            if (q2 <= 0) q2 = q * 0.3;
            if (std::abs(q2 - q) < 1e-9 * (q + 1e-9)) { q = q2; break; }
            q = q2;
        }
    }
    st.V = std::max(0.0, V + (qe2 - q) * dt);
    st.q = q;
    return q;
}

ModelState state_after_stop(const LawParams &lp, double Q_prev, double t_stop, double dt)
{
    const ModelParams &p = lp.model;
    const double T_t = lp.coef.T_t;
    ModelState st = steady_state(p, Q_prev);
    double t = 0.0;
    while (t < T_t - 1e-12) {
        step(p, st, Q_prev * std::max(0.0, 1 - (t + 0.5 * dt) / T_t), dt);
        t += dt;
    }
    t = 0.0;
    while (t < t_stop - 1e-12) {
        step(p, st, 0.0, dt);
        t += dt;
    }
    return st;
}

void deficits(const ModelParams &p, double Q, const ModelState &st, double &G1, double &D2)
{
    ModelState ss = steady_state(p, Q);
    G1 = std::max(0.0, ss.V - st.V);
    D2 = std::max(0.0, ss.V2 - st.V2);
}

// ===================================================================================== END law

// law_tuned._end_segments; v_floor = the effective coast floor, dt_coast = the coast step (coarser below end_coarse_v)
static std::vector<Segment> end_segments(double v, double A, const LawParams &lp, const ModelState *st0, double k_c, int n_t,
                                         double v_floor, double dt_coast)
{
    const ModelParams &p = lp.model;
    const double eta = lp.mach.eta, dt = lp.mach.end_dt;
    const double T_t = lp.coef.T_t, T_cmax = lp.coef.T_cmax;
    const double dtt = T_t / n_t;
    const double Ad  = eta * A;
    double t = 0.0;
    ModelState st = st0 == nullptr ? steady_state(p, eta * A * v) : *st0;
    std::vector<Segment> segs;
    double acc_L = 0., acc_E = 0., acc_t = 0.;
    // Bounded by T_cmax (one coast segment every dt_coast); the guard only protects from absurd parameters.
    const double t_guard = T_t + T_cmax + 10. * dt_coast + 1.;
    while (true) {
        double qc = t < T_t ? A * v * std::max(0.0, 1 - (t + 0.5 * dt) / T_t) : 0.0;
        double q  = step(p, st, eta * qc, dt);
        double vh = (1.0 + (k_c - 1.0) * std::min(1.0, (t + 0.5 * dt) / T_t)) * q / Ad;   // k_c ramped in over the taper
        acc_L += vh * dt; acc_E += qc * dt; acc_t += dt; t += dt;
        if (acc_t >= (t <= T_t + 1e-9 ? dtt : dt_coast) - 1e-9) {
            segs.push_back({ acc_L, acc_E, acc_t, t <= T_t + 1e-9 ? SegKind::Taper : SegKind::Coast, lp.mach.print_acc });
            acc_L = acc_E = acc_t = 0.;
            if (t > T_t && (vh < v_floor || t > T_t + T_cmax)) break;
        }
        if (t > t_guard) break;
    }
    return segs;
}

double v_floor_eff(double v, const LawParams &lp)
{
    const LawCoef &c = lp.coef;
    return c.coast_floor_rel > 0. ? std::min(c.v_floor, c.coast_floor_rel * v) : c.v_floor;
}

const char *end_stop_reason(const std::vector<Segment> &segs, double v, const LawParams &lp)
{
    std::vector<double> ts;
    for (const Segment &s : segs) if (s.kind == SegKind::Coast) ts.push_back(s.dt);
    if (py_sum(ts) > lp.coef.T_cmax) return "T_cmax";
    return lp.coef.coast_floor_rel > 0. && lp.coef.coast_floor_rel * v < lp.coef.v_floor ? "floor_rel" : "floor_abs";
}

std::vector<Segment> design_end(double v, double A, const LawParams &lp, const ModelState *st, double k_c, EndInfo *info)
{
    const MachineParams &m = lp.mach;
    const LawCoef &c = lp.coef;
    if (k_c < 0) k_c = lp.knobs.k_e(v, A, m.eta);
    const double vf = v_floor_eff(v, lp);
    const double n0 = std::max(8.0, std::ceil(A / (m.end_taper_n0_margin * m.icv_frac * m.icv / v)));
    std::vector<Segment> segs;
    double dtc = m.dt_coast;
    if (!(c.end_coarse_v > 0. && v < c.end_coarse_v)) {
        for (double mult : m.end_taper_mults) {
            segs = end_segments(v, A, lp, st, k_c, int(std::ceil(n0 * mult)), vf, dtc);
            if (check(segs, v, lp).empty()) break;
        }
    } else {
        // law_low.design_end_arm below V_COARSE: the largest taper count whose moves are all >= end_seg_min (and pass
        // check()), coast steps x1.25 until every coast move is >= end_seg_min (otherwise the whole END would be laid standing)
        const double seg_min = c.end_seg_min;
        auto all_ge = [seg_min](const std::vector<Segment> &sg, SegKind kind) {
            for (const Segment &q : sg) if (q.kind == kind && !(q.L >= seg_min)) return false;
            return true;
        };
        for (int round = 0;; ++round) {
            if (round > 200)
                throw Slic3r::RuntimeError(strfmt("Pellet screw law: END %gx%g: no coast discretisation with moves >= %g mm", v, A, seg_min));
            bool found = false;
            for (int n_t = int(n0); n_t > 0; --n_t) {
                segs = end_segments(v, A, lp, st, k_c, n_t, vf, dtc);
                if (all_ge(segs, SegKind::Taper) && check(segs, v, lp).empty()) { found = true; break; }
            }
            if (!found)
                throw Slic3r::RuntimeError(strfmt("Pellet screw law: END %gx%g: no taper discretisation with moves >= %g mm "
                                                  "(bead speed too low for the END law)", v, A, seg_min));
            if (all_ge(segs, SegKind::Coast)) break;
            dtc *= 1.25;
        }
    }
    if (info != nullptr) {
        std::vector<double> Ls, ts;
        for (const Segment &s : segs) if (s.kind == SegKind::Coast) { Ls.push_back(s.L); ts.push_back(s.dt); }
        info->v_floor = vf; info->k_c = k_c; info->coast_len = py_sum(Ls); info->coast_t = py_sum(ts); info->dt_coast = dtc;
        info->reason = end_stop_reason(segs, v, lp);
    }
    return segs;
}

// ===================================================================================== RESTART law

RestartParams restart_params(double v, double A, const LawParams &lp, double k_r)
{
    const LawCoef &c = lp.coef;
    const double eta = lp.mach.eta, Q_MAX = lp.mach.q_max, PRINT_ACC = lp.mach.print_acc;
    RestartParams r;
    r.Q = eta * A * v;
    if (k_r < 0) k_r = lp.knobs.k_r(v, A, eta);
    r.v_c  = std::min(v, std::max(3.0, c.c_v * lp.model.lam * Q_MAX / (eta * A)));
    r.a2   = std::min(PRINT_ACC, std::max(100.0, c.a_0 * std::pow(100.0 / r.Q, c.a_e)));
    double B = k_r * c.c_b * std::max(0.0, r.Q - c.q_0);
    r.L_b  = std::max(1.0, c.c_L * v);
    r.b    = 2.0 * B / (eta * A * r.L_b);
    r.x_s  = k_r * c.c_s * A * std::pow(100.0 / v, c.x_e);
    r.f    = k_r * c.c_f;
    r.L_B  = c.L_B;
    r.g    = c.c_g;
    return r;
}

std::vector<Segment> design_restart(double v, double A, double G1, double D2, const LawParams &lp,
                                    bool tail, double tail_max_L, const RestartParams *prm_in, RestartInfo *info)
{
    const MachineParams &m = lp.mach;
    const LawCoef &co = lp.coef;
    const double eta = m.eta, Q_MAX = m.q_max, ICV = m.icv, ICV_FRAC = m.icv_frac, L_STAND = m.l_stand, PRINT_ACC = m.print_acc;
    const RestartParams prm = prm_in == nullptr ? restart_params(v, A, lp) : *prm_in;
    const double tau2 = lp.model.tau2;
    std::vector<Segment> segs;

    // anchor: law_tuned max(0, formula); law_general (law_low 'cap') min(formula, anchor_cap_A A, f G1), <= anchor_max_cmd eta;
    // the filament Anchor replaces the formula and its A cap (1.5 mm nozzle, 2026-11-10: the formula, fitted on the 3 mm
    // nozzle, gives < 2 mm3 and the first ~3 mm after every restart stay empty), still within f G1 and the extrude-only limit
    double x_s = std::max(0.0, prm.x_s);
    const char *x_s_by = "formula";
    if (lp.knobs.anchor > 0.) {
        x_s = lp.knobs.anchor; x_s_by = "knob";
        if (prm.f * G1 < x_s) { x_s = prm.f * G1; x_s_by = "fG1"; }
    } else if (co.anchor_cap_A > 0.) {
        if (co.anchor_cap_A * A < x_s) { x_s = co.anchor_cap_A * A; x_s_by = "cap_A"; }
        if (prm.f * G1 < x_s)          { x_s = prm.f * G1;          x_s_by = "fG1"; }
    }
    if (co.anchor_max_cmd > 0. && co.anchor_max_cmd * eta < x_s) { x_s = co.anchor_max_cmd * eta; x_s_by = "eonly"; }
    if (x_s > 0.5) segs.push_back({ 0.0, x_s / eta, x_s / Q_MAX, SegKind::Anchor, PRINT_ACC });
    const double v_c = std::min(prm.v_c, v), a2 = prm.a2;
    double e_c = std::max(A, Q_MAX / (eta * v_c));           // E/mm with the screw at Q_MAX during the creep
    if (co.creep_cap_A > 0.) e_c = std::max(A, std::min(e_c, co.creep_cap_A * A));   // law_general: creep <= creep_cap_A A
    const double b = std::max(0.0, prm.b), L_b = std::max(0.5, prm.L_b);
    const double e_b0 = A * (1 + b);
    const double dmax = ICV_FRAC * ICV / v_c * 0.98;
    // step-down from the creep cross-section ec to e_b0 (law_low.design_restart_arm down())
    int nB = 1;
    double LB = 0., extra_B = 0.;
    std::vector<double> eB;
    auto down = [&](double ec, int &nB_, double &LB_, std::vector<double> &eB_) {
        nB_ = std::max(1, int(std::ceil(std::max(0.0, ec - e_b0) / dmax)));
        LB_ = std::max(prm.L_B, nB_ * L_STAND);
        eB_.assign(static_cast<size_t>(nB_), 0.);
        for (int k = 0; k < nB_; ++k) eB_[size_t(k)] = ec - (ec - e_b0) * (k + 1) / nB_;
        std::vector<double> xs; xs.reserve(eB_.size());
        for (double e : eB_) xs.push_back((e - A) * LB_ / nB_);
        return py_sum(xs) * eta;
    };
    extra_B = down(e_c, nB, LB, eB);
    const double La = std::max(0.0, (v * v - v_c * v_c) / (2 * a2)), Lr = std::max(La, L_b);
    const int    n  = std::max(1, int(std::ceil(Lr / 0.25)));
    const double dl = Lr / n;
    // acc: a pure feedrate ramp (vk follows a2), the ACCEL is never lowered (2026-11-08): a lowered ACCEL also lowers
    // Klipper's centripetal junction speed at every curve vertex (~46 mm/s with 0.25 mm pieces at a2 210), the
    // ramp lasting up to ~5x its design time at 200 mm/s on a D150 loop
    struct Rel { double L, e, vk; };
    std::vector<Rel> rel;
    double prev = eB.back();
    for (int k = 0; k < n; ++k) {
        double vk  = La > 0 ? std::sqrt(v_c * v_c + 2 * a2 * std::min(La, (k + 1) * dl)) : v;
        double tgt = A * (1 + b * std::max(0.0, 1 - (k + 0.5) * dl / L_b));
        double lim = ICV_FRAC * ICV / vk * 0.98;
        double e   = tgt < prev ? std::max(tgt, prev - lim) : std::min(tgt, prev + lim);
        e = std::min(e, Q_MAX / (eta * vk));
        rel.push_back({ dl, e, vk });
        prev = e;
    }
    while (std::abs(prev - A) > 1e-6) {
        prev = std::max(A, prev - ICV_FRAC * ICV / v * 0.98);
        rel.push_back({ 0.5, prev, v });
    }
    double extra_rel;
    {
        std::vector<double> xs; xs.reserve(rel.size());
        for (const Rel &r : rel) xs.push_back((r.e - A) * r.L);
        extra_rel = py_sum(xs) * eta;
    }
    const double X   = std::max(0.0, prm.f * G1 - x_s);
    bool fit = false;
    if (co.fit_total && X < extra_B + extra_rel - 1e-9) {
        // law_general fit_total: no room for a creep, the step-down starts lower so that its volume is what is left of f G1
        double lo_ = e_b0, hi_ = e_c;
        int nB_t; double LB_t; std::vector<double> eB_t;
        for (int it = 0; it < 60; ++it) {
            const double mid = 0.5 * (lo_ + hi_);
            if (down(mid, nB_t, LB_t, eB_t) + extra_rel > X) hi_ = mid;
            else                                              lo_ = mid;
        }
        e_c = lo_;
        extra_B = down(e_c, nB, LB, eB);
        fit = true;
    }
    const double L_c = e_c > A ? std::max(0.0, (X - extra_B - extra_rel) / ((e_c - A) * eta)) : 0.0;
    if (L_c >= L_STAND) segs.push_back({ L_c, e_c * L_c, L_c / v_c, SegKind::Creep, PRINT_ACC });
    for (double e : eB) segs.push_back({ LB / nB, e * LB / nB, LB / nB / v_c, SegKind::Down, PRINT_ACC });
    for (const Rel &r : rel) segs.push_back({ r.L, r.e * r.L, r.L / r.vk, SegKind::Acc, PRINT_ACC });

    const double g = tail ? prm.g : 0.0;
    if (g * D2 > 0.5) {
        const double dts = 0.1;
        double t = 0.0;
        std::vector<double> want;
        while (t < 3 * tau2 - 1e-9) {
            want.push_back(g * D2 * (std::exp(-t / tau2) - std::exp(-(t + dts) / tau2)) / eta / (v * dts));
            t += dts;
        }
        const double dx = ICV_FRAC * ICV / v * 0.95;
        std::vector<double> x; x.reserve(want.size());
        double prv = 0.0;
        for (double w : want) {
            prv = w > prv ? std::min(w, prv + dx) : std::max(w, prv - dx);
            x.push_back(prv);
        }
        const double short_ = py_sum(want) - py_sum(x);
        std::vector<char> ok(want.size());
        std::vector<double> ok_w;
        for (size_t i = 0; i < want.size(); ++i) {
            ok[i] = x[i] >= want[i] - 1e-12;
            if (ok[i]) ok_w.push_back(want[i]);
        }
        const double tot_ok = py_sum(ok_w);
        if (short_ > 0 && tot_ok > 0)
            for (size_t i = 0; i < x.size(); ++i) x[i] = x[i] + (ok[i] ? short_ * want[i] / tot_ok : 0.0);
        const double cap = std::max(0.0, Q_MAX / (eta * v) - A);
        double carry = 0.0;
        std::vector<double> xs_;
        for (double xk : x) {
            xk += carry;
            carry = std::max(0.0, xk - cap);
            xs_.push_back(std::min(xk, cap));
        }
        while (carry > 1e-6) {
            double xk = std::min(carry, cap);
            xs_.push_back(xk);
            carry -= xk;
            if (cap <= 0.) break;   // cannot happen with Q_MAX > eta A v; avoids an endless loop otherwise
        }
        double L0 = seg_length(segs), prev_e = A;
        for (double xk : xs_) {
            if (tail_max_L >= 0 && L0 + v * dts > tail_max_L + 1e-9) break;
            segs.push_back({ v * dts, (A + xk) * v * dts, dts, SegKind::Tail, PRINT_ACC });
            L0 += v * dts;
            prev_e = A + xk;
        }
        double e = prev_e;
        while (e - A > ICV_FRAC * ICV / v * 0.95) {   // cut in the middle: step down within the ICV rule
            e = std::max(A, e - ICV_FRAC * ICV / v * 0.95);
            segs.push_back({ 0.5, e * 0.5, 0.5 / v, SegKind::Tail, PRINT_ACC });
        }
    }
    if (info != nullptr) {
        info->x_s = x_s; info->x_s_law = prm.x_s; info->x_s_by = x_s_by; info->e_c = e_c; info->L_c = L_c; info->fit = fit;
        std::vector<double> xs;
        for (const Segment &s : segs) if (s.kind != SegKind::Tail) xs.push_back(s.E - A * s.L);
        info->inj = py_sum(xs) * eta;
    }
    return segs;
}

// ===================================================================================== checks / utilities

static std::string py_repr(double x);

std::vector<std::string> check(const std::vector<Segment> &segs, double v, const LawParams &lp)
{
    const MachineParams &m = lp.mach;
    std::vector<std::string> out;
    std::vector<const Segment*> mv;
    for (const Segment &s : segs)
        if (s.L >= m.l_stand) mv.push_back(&s);
    for (size_t i = 0; i + 1 < mv.size(); ++i) {
        const Segment &a = *mv[i], &c = *mv[i + 1];
        double vj = std::min(std::min(a.L / a.dt, c.L / c.dt), v);
        double de = std::abs(c.E / c.L - a.E / a.L);
        if (de * vj > m.icv_frac * m.icv + 1e-6)
            out.push_back(strfmt("E/mm step %.3f at %.1f mm/s (%s->%s)", de, vj, seg_kind_name(a.kind), seg_kind_name(c.kind)));
    }
    for (const Segment &s : segs) {
        if (s.E < -1e-9 || s.dt <= 0)
            out.push_back("bad segment {'L': " + py_repr(s.L) + ", 'E': " + py_repr(s.E) + ", 'dt': " + py_repr(s.dt) +
                          ", 'kind': '" + seg_kind_name(s.kind) + "', 'acc': " + py_repr(s.acc) + "}");
        if (s.dt > 0 && s.E / s.dt * m.eta > m.q_max * 1.001)
            out.push_back(strfmt("flow %.0f > Q_MAX (%s)", s.E / s.dt * m.eta, seg_kind_name(s.kind)));
    }
    return out;
}

std::vector<Segment> merge_standing(const std::vector<Segment> &segs, double l_stand)
{
    std::vector<Segment> out;
    bool pend = false;
    for (const Segment &s : segs) {
        if (s.L < l_stand) {
            if (pend) {
                Segment &p = out.back();
                p.L += s.L; p.E += s.E; p.dt += s.dt;
            } else {
                out.push_back(s);
                pend = true;
            }
            continue;
        }
        pend = false;
        out.push_back(s);
    }
    return out;
}

std::vector<Segment> truncate(const std::vector<Segment> &segs, double L_max, double l_stand)
{
    std::vector<Segment> out;
    double acc = 0.0;
    for (const Segment &q : segs) {
        if (acc + q.L <= L_max + 1e-9) { out.push_back(q); acc += q.L; continue; }
        double f = q.L > 0 ? (L_max - acc) / q.L : 0.0;
        if (f * q.L >= l_stand) {
            Segment c = q;
            c.L = q.L * f; c.E = q.E * f; c.dt = q.dt * f;
            out.push_back(c);
        }
        break;
    }
    return out;
}

// ===================================================================================== short-run policy B

PlannedRun plan_run(double v, double A, double L, double G1, double D2, const LawParams &lp, bool wall,
                    const std::vector<Segment> *end_in)
{
    const double eta = lp.mach.eta;
    PlannedRun pr;
    pr.end   = end_in != nullptr ? *end_in : design_end(v, A, lp, nullptr, lp.knobs.k_e(v, A, eta, wall));
    pr.L_end = seg_length(pr.end);
    const RestartParams prm  = restart_params(v, A, lp);
    std::vector<Segment> fast = design_restart(v, A, G1, D2, lp, false, -1., &prm, &pr.rinfo);
    pr.L_fast = seg_length(fast);
    if (L >= pr.L_fast + pr.L_end) {
        pr.plan    = RunPlan::Full;
        pr.restart = design_restart(v, A, G1, D2, lp, true, L - pr.L_end, &prm);
        return pr;
    }
    // Truncated short runs: restart knob k_r_trunc (if >= 0); L_fast is computed with that knob.
    if (lp.short_runs.k_r_trunc >= 0) {
        const RestartParams prm_t = restart_params(v, A, lp, lp.short_runs.k_r_trunc);
        fast      = design_restart(v, A, G1, D2, lp, false, -1., &prm_t, &pr.rinfo);
        pr.L_fast = seg_length(fast);
    }
    if (L >= pr.L_fast) {
        pr.plan    = RunPlan::FastEndTrunc;
        pr.restart = std::move(fast);
        pr.end     = truncate(pr.end, L - pr.L_fast, lp.mach.l_stand);
        // nothing of the END fits (leftover < l_stand): it is a truncated restart without an END, i.e. fast_trunc
        // (flange V10 2026-11-12: fast_end_trunc runs without an END header failed the audit)
        if (!pr.end.empty())
            return pr;
        pr.plan = RunPlan::FastTrunc;
        return pr;
    }
    pr.plan    = RunPlan::FastTrunc;
    pr.restart = truncate(fast, L, lp.mach.l_stand);
    pr.end.clear();
    return pr;
}

// ===================================================================================== self-test

// Python's round(x, 6): correctly rounded decimal rounding of the binary value.
static double round6(double x)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%.6f", x);
    return std::strtod(buf, nullptr);
}

// Python's float repr (shortest round-trip, 'e' notation for exp < -4 or >= 16), as json.dumps prints floats.
static std::string py_repr(double x)
{
    if (std::isnan(x)) return "NaN";
    if (std::isinf(x)) return x > 0 ? "Infinity" : "-Infinity";
    if (x == 0.) return std::signbit(x) ? "-0.0" : "0.0";
    char buf[64];
    for (int p = 1; p <= 17; ++p) {
        snprintf(buf, sizeof(buf), "%.*e", p - 1, x);
        if (std::strtod(buf, nullptr) == x) break;
    }
    std::string s(buf);
    size_t epos = s.find('e');
    int exp10 = std::atoi(s.c_str() + epos + 1);
    std::string mant = s.substr(0, epos);
    bool neg = !mant.empty() && mant[0] == '-';
    std::string digits;
    for (char ch : mant)
        if (ch >= '0' && ch <= '9') digits += ch;
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    std::string r;
    if (exp10 < -4 || exp10 >= 16) {
        r = digits.substr(0, 1);
        if (digits.size() > 1) r += "." + digits.substr(1);
        r += strfmt("e%c%02d", exp10 < 0 ? '-' : '+', std::abs(exp10));
    } else if (exp10 < 0) {
        r = "0." + std::string(size_t(-exp10 - 1), '0') + digits;
    } else {
        size_t intlen = size_t(exp10 + 1);
        if (digits.size() <= intlen) r = digits + std::string(intlen - digits.size(), '0') + ".0";
        else                         r = digits.substr(0, intlen) + "." + digits.substr(intlen);
    }
    return neg ? "-" + r : r;
}

static std::string r6(double x) { return py_repr(round6(x)); }

static std::string json_str(const std::string &s)
{
    std::string r = "\"";
    for (char ch : s) {
        if (ch == '"' || ch == '\\') r += '\\';
        r += ch;
    }
    return r + "\"";
}

// Python repr of a list of str (single quotes; the messages never contain quotes).
static std::string py_list_repr(const std::vector<std::string> &v, size_t max_n = size_t(-1))
{
    std::string r = "[";
    for (size_t i = 0; i < v.size() && i < max_n; ++i) r += (i ? ", '" : "'") + v[i] + "'";
    return r + "]";
}

static std::string json_list(const std::vector<std::string> &v)
{
    std::string r = "[";
    for (size_t i = 0; i < v.size(); ++i) r += (i ? ", " : "") + json_str(v[i]);
    return r + "]";
}

static std::string bead_name(int v, int A) { return std::to_string(v) + "x" + std::to_string(A); }

struct Summary {
    size_t n = 0;
    double L = 0., E = 0., T = 0.;
    struct Kind { SegKind kind; size_t n; double L, E; };
    std::vector<Kind> kinds;   // insertion order of the first occurrence (Python dict)
};

// make_law_json.summ (values NOT rounded here)
static Summary summ(const std::vector<Segment> &segs)
{
    Summary s;
    s.n = segs.size();
    std::vector<double> Ls, Es, Ts;
    for (const Segment &q : segs) {
        Ls.push_back(q.L); Es.push_back(q.E); Ts.push_back(q.dt);
        auto it = std::find_if(s.kinds.begin(), s.kinds.end(), [&q](const Summary::Kind &k) { return k.kind == q.kind; });
        if (it == s.kinds.end()) { s.kinds.push_back({ q.kind, 0, 0., 0. }); it = s.kinds.end() - 1; }
        ++it->n; it->L += q.L; it->E += q.E;   // plain += as in the reference
    }
    s.L = py_sum(Ls); s.E = py_sum(Es); s.T = py_sum(Ts);
    return s;
}

// kinds as a Python dict repr (quote = '\'') or as JSON (quote = '"')
static std::string kinds_repr(const Summary &s, char quote)
{
    std::string r = "{";
    for (size_t i = 0; i < s.kinds.size(); ++i) {
        const Summary::Kind &k = s.kinds[i];
        r += (i ? ", " : "") + std::string(1, quote) + seg_kind_name(k.kind) + std::string(1, quote) + ": [" +
             std::to_string(k.n) + ", " + r6(k.L) + ", " + r6(k.E) + "]";
    }
    return r + "}";
}

// json.dumps(summ(segs)) body without braces: "n": .., "L": .., "E": .., "T": .., "kinds": {..}
static std::string summ_json(const Summary &s)
{
    return "\"n\": " + std::to_string(s.n) + ", \"L\": " + r6(s.L) + ", \"E\": " + r6(s.E) + ", \"T\": " + r6(s.T) +
           ", \"kinds\": " + kinds_repr(s, '"');
}

// legacy self-test: selftest_ref_tuned_dry.txt (make_law_json.py build_tuned), law JSON without the law_general keys
static int self_test_tuned(const LawParams &lp, FILE *out)
{
    const double eta = lp.mach.eta;
    bool ok = true;
    std::vector<std::string> lines;

    // ---- intermediate
    {
        RestartParams p = restart_params(40, 4, lp);
        ModelState ss = steady_state(lp.model, eta * 160);
        std::string s = "intermediate: {\"restart_params_40x4\": {";
        s += "\"Q\": " + r6(p.Q) + ", \"x_s\": " + r6(p.x_s) + ", \"v_c\": " + r6(p.v_c) + ", \"f\": " + r6(p.f) +
             ", \"L_B\": " + r6(p.L_B) + ", \"a2\": " + r6(p.a2) + ", \"b\": " + r6(p.b) + ", \"L_b\": " + r6(p.L_b) +
             ", \"g\": " + r6(p.g) + "}";
        s += ", \"steady_state_157.44\": {\"V\": " + r6(ss.V) + ", \"V2\": " + r6(ss.V2) + ", \"q\": " + r6(ss.q) + "}";
        auto knob_block = [&](const Knobs &kn, const std::vector<std::pair<int, int>> &beads) {
            std::string b = "{";
            for (size_t i = 0; i < beads.size(); ++i) {
                int v = beads[i].first, A = beads[i].second;
                b += (i ? ", \"" : "\"") + bead_name(v, A) + "\": [" + r6(kn.k_r(v, A, eta)) + ", " + r6(kn.k_e(v, A, eta)) + "]";
            }
            return b + "}";
        };
        s += ", \"knobs_k_r_k_e\": " + knob_block(lp.knobs, { { 20, 4 }, { 100, 4 }, { 85, 6 } });
        Knobs ks = lp.knobs;
        ks.kr_1 = -0.2; ks.ke_1 = 0.1;
        s += ", \"knobs_slope_test kr_1=-0.2 ke_1=0.1\": " + knob_block(ks, { { 20, 4 }, { 100, 4 }, { 85, 6 }, { 5, 1 } });
        s += "}";
        lines.push_back(s);
    }

    // ---- END and RESTART of 7 beads x 4 stops
    const std::pair<int, int> beads[] = { { 20, 4 }, { 40, 4 }, { 60, 4 }, { 100, 4 }, { 85, 6 }, { 45, 7 }, { 50, 5 } };
    const double t_stops[] = { 3.3 + 0.75 + 0.3, 3.3 + 3.0 + 0.3, 3.3 + 8.0 + 0.3, 3.3 + 30.0 + 0.3 };
    for (const auto &bd : beads) {
        const int v = bd.first, A = bd.second;
        std::vector<Segment> end = design_end(v, A, lp);
        std::vector<std::string> bad = check(end, v, lp);
        ok &= bad.empty();
        std::vector<Segment> co, ta;
        for (const Segment &s : end) (s.kind == SegKind::Coast ? co : ta).push_back(s);
        double v_coast_first = co.empty() ? 0. : co.front().L / co.front().dt;
        double v_last        = end.empty() ? 0. : end.back().L / end.back().dt;
        Summary se = summ(end);
        lines.push_back(strfmt("END %s: n %zu taper %zu L %.4f E %.4f T %.4f Ltaper %.4f Lcoast %.4f v_coast0 %.3f v_last %.3f ",
                               bead_name(v, A).c_str(), end.size(), ta.size(), round6(se.L), round6(se.E), round6(se.T),
                               round6(seg_length(ta)), round6(seg_length(co)), round6(v_coast_first), round6(v_last)) +
                        (bad.empty() ? std::string("OK") : py_list_repr(bad, 2)));
        for (double t_stop : t_stops) {
            ModelState st = state_after_stop(lp, eta * A * v, t_stop);
            double G1, D2;
            deficits(lp.model, eta * A * v, st, G1, D2);
            std::vector<Segment> segs = design_restart(v, A, G1, D2, lp);
            std::vector<std::string> rbad = check(segs, v, lp);
            ok &= rbad.empty();   // guardrail: a RESTART that does not pass check() is a failure
            Summary sr = summ(segs);
            std::vector<Segment> nontail;
            for (const Segment &s : segs) if (s.kind != SegKind::Tail) nontail.push_back(s);
            lines.push_back(strfmt("RESTART %s t_stop %5.2f: G1 %.4f D2 %.4f n %zu L %.4f E %.4f T %.4f L_fast %.3f kinds ",
                                   bead_name(v, A).c_str(), t_stop, G1, D2, sr.n, round6(sr.L), round6(sr.E), round6(sr.T),
                                   round6(seg_length(nontail))) +
                            kinds_repr(sr, '\'') + " " + (rbad.empty() ? std::string("OK") : py_list_repr(rbad, 2)));
        }
    }

    // ---- EXTRA
    {
        std::vector<Segment> segs = design_restart(40, 4, 143.6363, 30.4876, lp, true, 120);
        lines.push_back("EXTRA {\"case\": \"design_restart(40,4,143.6363,30.4876,tail_max_L=120)\", " + summ_json(summ(segs)) + "}");
    }
    {
        ModelState st = state_after_stop(lp, 157.44, 2.0);
        std::vector<Segment> e2 = design_end(40, 4, lp, &st);
        lines.push_back("EXTRA {\"case\": \"design_end(40,4,st=state_after_stop(157.44,2.0))\", \"st\": {\"V\": " + r6(st.V) +
                        ", \"V2\": " + r6(st.V2) + ", \"q\": " + r6(st.q) + "}, " + summ_json(summ(e2)) + "}");
    }
    for (double kr : { 0.46, 0.60, 1.0 }) {
        RestartParams prm = restart_params(85, 6, lp, kr);
        std::vector<Segment> segs = design_restart(85, 6, 250.0, 90.0, lp, false, -1., &prm);
        lines.push_back("EXTRA {\"case\": \"design_restart(85,6,G1=250,D2=90,k_r=" + py_repr(kr) + ",tail=False)\", \"x_s\": " + r6(prm.x_s) +
                        ", \"f\": " + r6(prm.f) + ", \"b\": " + r6(prm.b) + ", " + summ_json(summ(segs)) + "}");
        // Guardrail (not in the reference, printed only on failure): every RESTART must pass check().
        std::vector<std::string> rbad = check(segs, 85, lp);
        if (!rbad.empty()) {
            ok = false;
            lines.push_back("GUARDRAIL EXTRA k_r=" + py_repr(kr) + ": " + py_list_repr(rbad, 4));
        }
    }
    for (double ke : { 0.6, 1.0, 1.3 }) {
        std::vector<Segment> e3 = design_end(85, 6, lp, nullptr, ke);
        lines.push_back("EXTRA {\"case\": \"design_end(85,6,k_c=" + py_repr(ke) + ")\", " + summ_json(summ(e3)) +
                        ", \"check\": " + json_list(check(e3, 85, lp)) + "}");
    }

    // ---- POLICY_B
    struct PolCase { int v, A; std::vector<int> Ls; };
    const PolCase pol_cases[] = { { 40, 4, { 10, 25, 40, 60, 200 } }, { 80, 4, { 15, 45, 60, 90, 400 } }, { 100, 4, { 60, 120, 450 } } };
    for (const PolCase &pc : pol_cases) {
        ModelState st = state_after_stop(lp, eta * pc.A * pc.v, 6.6);
        double G1, D2;
        deficits(lp.model, eta * pc.A * pc.v, st, G1, D2);
        for (int L : pc.Ls) {
            PlannedRun pr = plan_run(pc.v, pc.A, L, G1, D2, lp);
            Summary rs = summ(pr.restart);
            Summary en = summ(pr.end);
            double used = round6(seg_length(pr.restart) + seg_length(pr.end));
            lines.push_back(strfmt("POLICY_B %s L %d: %s L_fast %.3f L_end %.3f restart n %zu L %.3f E %.3f | end n %zu L %.3f | used %.3f",
                                   bead_name(pc.v, pc.A).c_str(), L, run_plan_name(pr.plan), pr.L_fast, pr.L_end, rs.n, round6(rs.L),
                                   round6(rs.E), pr.end.empty() ? size_t(0) : en.n, pr.end.empty() ? 0. : round6(en.L), used));
            // Guardrail (not in the reference, printed only on failure): the plan must pass check() and fit the run.
            std::vector<std::string> pbad = check(pr.restart, pc.v, lp);
            std::vector<std::string> ebad = check(pr.end, pc.v, lp);
            pbad.insert(pbad.end(), ebad.begin(), ebad.end());
            if (seg_length(pr.restart) + seg_length(pr.end) > L + 1e-6)
                pbad.push_back(strfmt("plan longer than the run (%.6f > %d)", seg_length(pr.restart) + seg_length(pr.end), L));
            if (!pbad.empty()) {
                ok = false;
                lines.push_back("GUARDRAIL POLICY_B " + bead_name(pc.v, pc.A) + " L " + std::to_string(L) + ": " + py_list_repr(pbad, 4));
            }
        }
    }

    lines.push_back(std::string("SELF-TEST ") + (ok ? "OK" : "FAILED"));
    if (out != nullptr) {
        for (const std::string &l : lines) { fputs(l.c_str(), out); fputc('\n', out); }
        fflush(out);
    }
    return ok ? 0 : 1;
}

// law_general self-test: selftest_ref_general.txt (make_law_json.py build_general, law_general.py), same order and format
static int self_test_general(const LawParams &lp, FILE *out)
{
    const double eta = lp.mach.eta;
    const LawCoef &c = lp.coef;
    bool ok = true;
    std::vector<std::string> lines;

    // ---- intermediate
    {
        RestartParams p = restart_params(40, 4, lp);
        ModelState ss = steady_state(lp.model, eta * 160);
        std::string s = "intermediate: {\"restart_params_40x4\": {";
        s += "\"Q\": " + r6(p.Q) + ", \"x_s\": " + r6(p.x_s) + ", \"v_c\": " + r6(p.v_c) + ", \"f\": " + r6(p.f) +
             ", \"L_B\": " + r6(p.L_B) + ", \"a2\": " + r6(p.a2) + ", \"b\": " + r6(p.b) + ", \"L_b\": " + r6(p.L_b) +
             ", \"g\": " + r6(p.g) + "}";
        s += ", \"steady_state_157.44\": {\"V\": " + r6(ss.V) + ", \"V2\": " + r6(ss.V2) + ", \"q\": " + r6(ss.q) + "}";
        auto knob_block = [&](const Knobs &kn, const std::vector<std::pair<int, int>> &beads) {
            std::string b = "{";
            for (size_t i = 0; i < beads.size(); ++i) {
                int v = beads[i].first, A = beads[i].second;
                b += (i ? ", \"" : "\"") + bead_name(v, A) + "\": [" + r6(kn.k_r(v, A, eta)) + ", " + r6(kn.k_e(v, A, eta)) + "]";
            }
            return b + "}";
        };
        s += ", \"knobs_k_r_k_e\": " + knob_block(lp.knobs, { { 20, 4 }, { 100, 4 }, { 85, 6 } });
        Knobs ks = lp.knobs;
        ks.kr_1 = -0.2; ks.ke_1 = 0.1;
        s += ", \"knobs_slope_test kr_1=-0.2 ke_1=0.1\": " + knob_block(ks, { { 20, 4 }, { 100, 4 }, { 85, 6 }, { 5, 1 } });
        s += ", \"ke_wall\": {";
        const std::pair<int, int> wb[] = { { 4, 4 }, { 10, 4 }, { 40, 4 }, { 80, 4 }, { 100, 4 } };
        for (size_t i = 0; i < 5; ++i)
            s += (i ? ", \"" : "\"") + bead_name(wb[i].first, wb[i].second) + "\": " + r6(lp.knobs.k_e(wb[i].first, wb[i].second, eta, true));
        s += "}, \"caps\": {\"anchor_cap_A\": " + r6(c.anchor_cap_A) + ", \"anchor_max_cmd\": " + r6(c.anchor_max_cmd) +
             ", \"creep_cap_A\": " + r6(c.creep_cap_A) + ", \"fit_total\": " + r6(c.fit_total ? 1. : 0.) +
             ", \"coast_floor_rel\": " + r6(c.coast_floor_rel) + ", \"end_coarse_v\": " + r6(c.end_coarse_v) +
             ", \"end_seg_min\": " + r6(c.end_seg_min) + "}, \"v_floor_eff\": {";
        const int vf[] = { 1, 2, 3, 4, 5, 20 };
        for (size_t i = 0; i < 6; ++i) s += (i ? ", \"" : "\"") + std::to_string(vf[i]) + "\": " + r6(v_floor_eff(vf[i], lp));
        s += "}}";
        lines.push_back(s);
    }

    // ---- END (+ END_WALL) lines
    auto end_line = [&](const char *tag, int v, int A, bool wall) {
        EndInfo info;
        std::vector<Segment> end = design_end(v, A, lp, nullptr, lp.knobs.k_e(v, A, eta, wall), &info);
        std::vector<std::string> bad = check(end, v, lp);
        ok &= bad.empty();
        std::vector<Segment> co, ta;
        for (const Segment &s : end) (s.kind == SegKind::Coast ? co : ta).push_back(s);
        double v_coast_first = co.empty() ? 0. : co.front().L / co.front().dt;
        double v_last        = end.empty() ? 0. : end.back().L / end.back().dt;
        double min_move = end.empty() ? 0. : end.front().L;
        for (const Segment &s : end) min_move = std::min(min_move, s.L);
        Summary se = summ(end);
        lines.push_back(strfmt("%s %s: ", tag, bead_name(v, A).c_str()) + (wall ? strfmt("k_e %.6f ", info.k_c) : std::string()) +
                        strfmt("n %zu taper %zu L %.4f E %.4f T %.4f Ltaper %.4f Lcoast %.4f v_coast0 %.3f v_last %.3f stop %s "
                               "v_floor %.3f min_move %.4f ", end.size(), ta.size(), round6(se.L), round6(se.E), round6(se.T),
                               round6(seg_length(ta)), round6(seg_length(co)), round6(v_coast_first), round6(v_last), info.reason,
                               round6(info.v_floor), round6(min_move)) +
                        (bad.empty() ? std::string("OK") : py_list_repr(bad, 2)));
    };
    const std::pair<int, int> beads[] = { { 20, 4 }, { 40, 4 }, { 60, 4 }, { 100, 4 }, { 85, 6 }, { 45, 7 }, { 50, 5 },
                                          { 1, 4 }, { 2, 4 }, { 3, 4 }, { 5, 4 }, { 8, 4 }, { 12, 4 }, { 5, 6 }, { 8, 5 } };
    const std::vector<double> t_stops_hi { 3.3 + 0.75 + 0.3, 3.3 + 3.0 + 0.3, 3.3 + 8.0 + 0.3, 3.3 + 30.0 + 0.3 };
    const std::vector<double> t_stops_lo { 3.0, 6.6 };
    for (size_t bi = 0; bi < sizeof(beads) / sizeof(beads[0]); ++bi) {
        const int v = beads[bi].first, A = beads[bi].second;
        end_line("END", v, A, false);
        for (double t_stop : (bi < 7 ? t_stops_hi : t_stops_lo)) {
            ModelState st = state_after_stop(lp, eta * A * v, t_stop);
            double G1, D2;
            deficits(lp.model, eta * A * v, st, G1, D2);
            RestartInfo ri;
            std::vector<Segment> segs = design_restart(v, A, G1, D2, lp, true, -1., nullptr, &ri);
            std::vector<std::string> rbad = check(segs, v, lp);
            ok &= rbad.empty();
            Summary sr = summ(segs);
            std::vector<Segment> nontail;
            for (const Segment &s : segs) if (s.kind != SegKind::Tail) nontail.push_back(s);
            lines.push_back(strfmt("RESTART %s t_stop %5.2f: G1 %.4f D2 %.4f n %zu L %.4f E %.4f T %.4f L_fast %.3f kinds ",
                                   bead_name(v, A).c_str(), t_stop, G1, D2, sr.n, round6(sr.L), round6(sr.E), round6(sr.T),
                                   round6(seg_length(nontail))) +
                            kinds_repr(sr, '\'') + strfmt(" x_s %.4f by %s e_c %.4f fit %d inj %.4f ", ri.x_s, ri.x_s_by, ri.e_c,
                                                          ri.fit ? 1 : 0, ri.inj) +
                            (rbad.empty() ? std::string("OK") : py_list_repr(rbad, 2)));
        }
    }
    for (const auto &wbd : { std::make_pair(40, 4), std::make_pair(80, 4), std::make_pair(10, 4), std::make_pair(4, 4) })
        end_line("END_WALL", wbd.first, wbd.second, true);

    // ---- EXTRA
    {
        std::vector<Segment> segs = design_restart(40, 4, 143.6363, 30.4876, lp, true, 120);
        lines.push_back("EXTRA {\"case\": \"design_restart(40,4,143.6363,30.4876,tail_max_L=120)\", " + summ_json(summ(segs)) + "}");
    }
    {
        ModelState st = state_after_stop(lp, 157.44, 2.0);
        std::vector<Segment> e2 = design_end(40, 4, lp, &st);
        lines.push_back("EXTRA {\"case\": \"design_end(40,4,st=state_after_stop(157.44,2.0))\", \"st\": {\"V\": " + r6(st.V) +
                        ", \"V2\": " + r6(st.V2) + ", \"q\": " + r6(st.q) + "}, " + summ_json(summ(e2)) + "}");
    }
    for (double kr : { 0.46, 0.60, 1.0 }) {
        RestartParams prm = restart_params(85, 6, lp, kr);
        std::vector<Segment> segs = design_restart(85, 6, 250.0, 90.0, lp, false, -1., &prm);
        lines.push_back("EXTRA {\"case\": \"design_restart(85,6,G1=250,D2=90,k_r=" + py_repr(kr) + ",tail=False)\", \"x_s\": " + r6(prm.x_s) +
                        ", \"f\": " + r6(prm.f) + ", \"b\": " + r6(prm.b) + ", " + summ_json(summ(segs)) + "}");
        std::vector<std::string> rbad = check(segs, 85, lp);
        if (!rbad.empty()) {
            ok = false;
            lines.push_back("GUARDRAIL EXTRA k_r=" + py_repr(kr) + ": " + py_list_repr(rbad, 4));
        }
    }
    for (double ke : { 0.6, 1.0, 1.3 }) {
        std::vector<Segment> e3 = design_end(85, 6, lp, nullptr, ke);
        lines.push_back("EXTRA {\"case\": \"design_end(85,6,k_c=" + py_repr(ke) + ")\", " + summ_json(summ(e3)) +
                        ", \"check\": " + json_list(check(e3, 85, lp)) + "}");
    }
    {
        RestartInfo ri;
        std::vector<Segment> segs = design_restart(5, 6, 150.0, 10.0, lp, true, -1., nullptr, &ri);
        lines.push_back("EXTRA {\"case\": \"design_restart(5,6,G1=150,D2=10)\", \"x_s\": " + r6(ri.x_s) + ", \"x_s_by\": " +
                        json_str(ri.x_s_by) + ", " + summ_json(summ(segs)) + "}");
        ModelState st = state_after_stop(lp, eta * 8, 1.0);
        std::vector<Segment> e4 = design_end(2, 4, lp, &st);
        lines.push_back("EXTRA {\"case\": \"design_end(2,4,st=state_after_stop(7.872,1.0))\", " + summ_json(summ(e4)) +
                        ", \"check\": " + json_list(check(e4, 2, lp)) + "}");
    }

    // ---- POLICY_B (also at low speed and on walls)
    struct PolCase { int v, A; std::vector<int> Ls; bool wall; };
    const PolCase pol_cases[] = { { 40, 4, { 10, 25, 40, 60, 200 }, false }, { 80, 4, { 15, 45, 60, 90, 400 }, false },
                                  { 100, 4, { 60, 120, 450 }, false }, { 1, 4, { 1, 3, 8, 30 }, false }, { 2, 4, { 1, 4, 10, 40 }, false },
                                  { 5, 4, { 2, 6, 12, 60 }, false }, { 8, 5, { 3, 10, 20, 80 }, false }, { 12, 4, { 4, 12, 25, 100 }, false },
                                  { 40, 4, { 25, 40, 200 }, true }, { 5, 4, { 6, 12, 60 }, true } };
    for (const PolCase &pc : pol_cases) {
        ModelState st = state_after_stop(lp, eta * pc.A * pc.v, 6.6);
        double G1, D2;
        deficits(lp.model, eta * pc.A * pc.v, st, G1, D2);
        for (int L : pc.Ls) {
            PlannedRun pr = plan_run(pc.v, pc.A, L, G1, D2, lp, pc.wall);
            Summary rs = summ(pr.restart);
            Summary en = summ(pr.end);
            double used = round6(seg_length(pr.restart) + seg_length(pr.end));
            lines.push_back(strfmt("POLICY_B %s%s L %d: %s L_fast %.3f L_end %.3f restart n %zu L %.3f E %.3f | end n %zu L %.3f | used %.3f",
                                   bead_name(pc.v, pc.A).c_str(), pc.wall ? " wall" : "", L, run_plan_name(pr.plan), pr.L_fast, pr.L_end,
                                   rs.n, round6(rs.L), round6(rs.E), pr.end.empty() ? size_t(0) : en.n, pr.end.empty() ? 0. : round6(en.L),
                                   used));
            std::vector<std::string> pbad = check(pr.restart, pc.v, lp);
            std::vector<std::string> ebad = check(pr.end, pc.v, lp);
            pbad.insert(pbad.end(), ebad.begin(), ebad.end());
            if (seg_length(pr.restart) + seg_length(pr.end) > L + 1e-6)
                pbad.push_back(strfmt("plan longer than the run (%.6f > %d)", seg_length(pr.restart) + seg_length(pr.end), L));
            if (!pbad.empty()) {
                ok = false;
                lines.push_back("GUARDRAIL POLICY_B " + bead_name(pc.v, pc.A) + " L " + std::to_string(L) + ": " + py_list_repr(pbad, 4));
            }
        }
    }

    lines.push_back(std::string("SELF-TEST ") + (ok ? "OK" : "FAILED"));
    if (out != nullptr) {
        for (const std::string &l : lines) { fputs(l.c_str(), out); fputc('\n', out); }
        fflush(out);
    }
    return ok ? 0 : 1;
}

int self_test(const LawParams &lp, FILE *out)
{
    return lp.coef.general ? self_test_general(lp, out) : self_test_tuned(lp, out);
}

} // namespace ScrewLaw

// ===================================================================================== the stage (C1-C2)
//
// Design choices (MVP_DESIGN sec. 2.1, sec. 6):
// - Chunks are the layers of the CoolingBuffer. The output of a chunk never waits for the next one (GCode.cpp
//   has no flush call): runs are closed at the chunk end (a run that would continue across a boundary without a
//   stop is split there and counted, chunk_splits) and the annotations are emitted with their chunk.
//   The TIMING looks ahead across the boundary: the unsettled tail of a chunk (the moves whose junction speeds
//   still depend on what follows, i.e. the last deceleration distance) is not integrated in the model yet; it
//   is re-timed together with the next chunk (move_time). The timing and the model are therefore those of the
//   whole file planned at once; only a restart inside an unsettled tail (never at a layer change, where the
//   restart is in the next chunk) uses the provisional end-of-chunk = stop timing (counted, "provisional").
// - STOP = in the gap after an extrusion: XY travel (summed path) >= stop_travel_mm, or a Z move without
//   extrusion, or a G4, or a retraction (E < 0, also during a wipe). Extrusions with a Z change (scarf) are
//   extrusions. Short gaps stay inside the run. With machine.stop_travel_counts_z the Z moves add their |dZ| to the
//   travel instead of being a stop: a layer change with a stacked seam is a short gap; process_layer then cuts the
//   chunks at the first extrusion of each layer, so that the layer change is in the same chunk as the run before it.
// - Model: law_tuned.step on a fixed grid t = i * sim_dt over the whole print, commanded screw flow sampled
//   at the grid points from the trapezoid of the move (as kp2.timeline), delivered = eta * commanded,
//   negative flows (retractions, reverse) = screw stopped. Stops are just moves with zero screw flow.
// - First run: the state before START_PRINT is unknown. Assumed: steady at the Q of the first run, END taper,
//   then a stop of machine.first_stop_s (the START macro: purge, parking, ...) plus the G-code time measured
//   from the stage start (or from the last START_PRINT / *PURGE* line if the stage sees it) to the first
//   extrusion. Logged as an assumption.

namespace ScrewLaw {

const char *stage_mode_name(StageMode m)
{
    switch (m) {
    case StageMode::Emit:     return "emit";
    case StageMode::Dry:      return "dry";
    case StageMode::Annotate: return "annotate";
    }
    return "?";
}

const char *move_type_name(MoveType t)
{
    switch (t) {
    case MoveType::Extrude: return "extrude";
    case MoveType::Travel:  return "travel";
    case MoveType::ZMove:   return "zmove";
    case MoveType::EOnly:   return "eonly";
    case MoveType::Retract: return "retract";
    case MoveType::Dwell:   return "dwell";
    case MoveType::Accel:   return "accel";
    case MoveType::Other:   return "other";
    }
    return "?";
}

} // namespace ScrewLaw

using ScrewLaw::strfmt;

namespace {

using ScrewLaw::Move;
using ScrewLaw::MoveType;

inline bool sl_space(char c) { return c == ' ' || c == '\t'; }
inline char sl_upper(char c) { return (c >= 'a' && c <= 'z') ? char(c - 'a' + 'A') : c; }

// Number at p (fast_float, locale independent; '+' accepted); p advanced on success.
bool sl_num(const char *&p, const char *end, double &out)
{
    const char *q = p;
    if (q < end && *q == '+') ++q;
    auto r = fast_float::from_chars(q, end, out);
    if (r.ptr == q || r.ec != std::errc()) return false;
    p = r.ptr;
    return true;
}

// Classic G-code words "X10.5 Y.3 E-.1" after the command word; stops at ';'. mask bit = letter - 'A'.
struct Words {
    unsigned mask = 0;
    double   val[26] {};
    bool has(char c) const { return (mask >> (c - 'A')) & 1u; }
    double get(char c) const { return val[c - 'A']; }
};

void sl_words(const char *p, const char *end, Words &w)
{
    while (p < end) {
        char c = *p;
        if (c == ';') break;
        if (sl_space(c)) { ++p; continue; }
        c = sl_upper(c);
        ++p;
        if (c >= 'A' && c <= 'Z') {
            double v;
            if (sl_num(p, end, v)) { w.val[c - 'A'] = v; w.mask |= 1u << (c - 'A'); continue; }
        }
        while (p < end && !sl_space(*p) && *p != ';') ++p;   // skip a malformed word
    }
}

// Offset of the first line of g that extrudes (G0-G3 with an X or Y word and E > 0, relative E), npos if none.
size_t sl_first_extrusion(const std::string &g)
{
    const char *base = g.data();
    size_t pos = 0;
    while (pos < g.size()) {
        const void *nl = std::memchr(base + pos, '\n', g.size() - pos);
        const size_t line_end = nl ? size_t(static_cast<const char*>(nl) - base) : g.size();
        const char *p = base + pos, *end = base + line_end;
        while (p < end && sl_space(*p)) ++p;
        const bool g0123 = end - p >= 2 && sl_upper(p[0]) == 'G' && p[1] >= '0' && p[1] <= '3' &&
                           (end - p == 2 || (!(p[2] >= '0' && p[2] <= '9') && p[2] != '.'));   // not G10, G1.5
        if (g0123) {
            Words wd;
            sl_words(p + 2, end, wd);
            if ((wd.has('X') || wd.has('Y')) && wd.has('E') && wd.get('E') > 1e-9) return pos;
        }
        pos = nl ? line_end + 1 : g.size();
    }
    return std::string::npos;
}

// Klipper extended parameter KEY=value (case-insensitive key) in [p, end); false if missing.
bool sl_param(const char *p, const char *end, const char *key, double &out)
{
    const size_t kl = std::strlen(key);
    while (p < end) {
        while (p < end && sl_space(*p)) ++p;
        if (p >= end || *p == ';') return false;
        const char *w = p;
        while (p < end && !sl_space(*p) && *p != '=' && *p != ';') ++p;
        bool match = size_t(p - w) == kl;
        for (size_t i = 0; match && i < kl; ++i) match = sl_upper(w[i]) == key[i];
        if (p < end && *p == '=') {
            ++p;
            const char *vbeg = p;
            while (p < end && !sl_space(*p) && *p != ';') ++p;
            if (match) {
                const char *q = vbeg;
                double v;
                if (sl_num(q, p, v)) { out = v; return true; }
                return false;
            }
        }
    }
    return false;
}

bool sl_starts(const char *p, const char *end, const char *pref)
{
    const size_t n = std::strlen(pref);
    return size_t(end - p) >= n && std::memcmp(p, pref, n) == 0;
}

// kp2.s_at speed: head speed along the move at tau seconds from its start.
inline double sl_speed_at(const Move &m, double tau)
{
    tau = std::min(std::max(tau, 0.0), m.ta + m.tc + m.td);
    if (tau <= m.ta) return m.v0 + m.a * tau;
    if (tau <= m.ta + m.tc) return m.vc;
    return m.vc - m.a * (tau - m.ta - m.tc);
}

// kplanner.junction(m0, m1, klipper=True)
double sl_junction(const Move &m0, const Move &m1, double e_icv)
{
    if (m0.type == MoveType::Dwell || m1.type == MoveType::Dwell) return 0.0;
    if (m0.eonly || m1.eonly) return 0.0;
    if (m0.arc || m1.arc) return 0.0;   // not in kplanner (no arcs there): conservative
    const double c = m0.dir[0] * m1.dir[0] + m0.dir[1] * m1.dir[1] + m0.dir[2] * m1.dir[2];
    double vj = std::min(m0.v, m1.v);
    const double jc = -c;
    const double sin_d2 = std::sqrt(std::max(0.5 * (1.0 - jc), 0.0)), cos_d2 = std::sqrt(std::max(0.5 * (1.0 + jc), 0.0));
    const double oms = 1.0 - sin_d2;
    if (oms > 0.0 && cos_d2 > 0.0) {
        const double R_jd = sin_d2 / oms, s2m1 = std::sqrt(2.0) - 1.0;
        const double v2 = std::min(std::min(R_jd * m1.scv * m1.scv * s2m1, R_jd * m0.scv * m0.scv * s2m1),
                                   std::min(2.0 * m1.L * m1.a * 0.25 * sin_d2 / cos_d2, 2.0 * m0.L * m0.a * 0.25 * sin_d2 / cos_d2));
        vj = std::min(vj, std::sqrt(std::max(0.0, v2)));
    }
    const double de = std::abs(m1.epm - m0.epm);
    if (de > 1e-9) vj = std::min(vj, e_icv / de);
    return vj;
}

} // namespace

#ifdef SCREWLAW_STANDALONE
#define SL_LOG_INFO(expr)  do { std::ostringstream sl_os_; sl_os_ << expr; fprintf(stderr, "[info] %s\n", sl_os_.str().c_str()); } while (0)
#define SL_LOG_WARN(expr)  do { std::ostringstream sl_os_; sl_os_ << expr; fprintf(stderr, "[warning] %s\n", sl_os_.str().c_str()); } while (0)
#define SL_LOG_ERROR(expr) do { std::ostringstream sl_os_; sl_os_ << expr; fprintf(stderr, "[error] %s\n", sl_os_.str().c_str()); } while (0)
#else
#define SL_LOG_INFO(expr)  BOOST_LOG_TRIVIAL(info) << expr
#define SL_LOG_WARN(expr)  BOOST_LOG_TRIVIAL(warning) << expr
#define SL_LOG_ERROR(expr) BOOST_LOG_TRIVIAL(error) << expr
#endif

// machine.stop_travel_mm / stop_travel_counts_z of the law loaded by the last create (exports are sequential), read by
// GCode::needs_retraction
static double s_active_stop_travel_mm = 3.0;
static bool   s_active_stop_travel_counts_z = false;

bool PelletScrewLaw::enabled_from_env()
{
    static const bool on = [] {
        const char *p = std::getenv("GINGER_SCREW_LAW");
        return p != nullptr && *p != '\0';
    }();
    return on;
}

#ifndef SCREWLAW_STANDALONE
static bool env_flag(const char *name)
{
    const char *v = std::getenv(name);
    return v != nullptr && std::strcmp(v, "1") == 0;
}

bool PelletScrewLaw::enabled(const PrintConfig &config)
{
    return enabled_from_env() || (!config.screw_law_enable.values.empty() && config.screw_law_enable.get_at(0));
}

// Keys the law takes over, with the forced value (serialized, one element of a vector option). The retract keys also
// have a filament_<key> override, forced the same way when it is set (an override wins over the printer value).
// z_hop is special: raised to the exit hop when lower (the law needs a lift at every stop).
static const std::vector<std::pair<std::string, std::string>> &takeover_table()
{
    static const std::vector<std::pair<std::string, std::string>> t = {
        { "retraction_length", "0" },          { "retract_restart_extra", "0" }, { "wipe", "0" },
        { "retract_lift_above", "0" },         { "retract_lift_below", "0" },    { "z_hop_types", "Normal Lift" },
        { "use_firmware_retraction", "0" },
        { "wipe_on_loops", "0" },              { "wipe_before_external_loop", "0" },
        { "seam_slope_type", "none" },         { "ironing_type", "no ironing" },
        // pressure advance: explicitly 0 (enabled with value 0 -> Orca writes SET_PRESSURE_ADVANCE ADVANCE=0, lab rule)
        { "enable_pressure_advance", "1" },    { "pressure_advance", "0" },     { "adaptive_pressure_advance", "0" },
        { "max_volumetric_extrusion_rate_slope", "0" },
    };
    return t;
}

const std::vector<std::string> &PelletScrewLaw::takeover_keys()
{
    static const std::vector<std::string> keys = [] {
        std::vector<std::string> k;
        for (const auto &kv : takeover_table()) k.push_back(kv.first);
        k.push_back("z_hop");
        return k;
    }();
    return keys;
}

std::vector<std::string> PelletScrewLaw::takeover(DynamicPrintConfig &config)
{
    std::vector<std::string> changed;
    const auto *en = config.option<ConfigOptionBools>("screw_law_enable");
    if (!enabled_from_env() && !(en != nullptr && !en->values.empty() && en->get_at(0)))
        return changed;
    double hop = ScrewLaw::StopParams().exit_hop_mm;   // the law's exit hop (default when the JSON cannot be read here)
    try {
        if (enabled_from_env())
            hop = ScrewLaw::LawParams::from_json_file(std::getenv("GINGER_SCREW_LAW")).stop.exit_hop_mm;
        else if (const auto *p = config.option<ConfigOptionStrings>("screw_law_parameters"); p != nullptr && !p->values.empty() &&
                 p->get_at(0).find_first_not_of(" \t\r\n") != std::string::npos)
            hop = ScrewLaw::LawParams::from_json_text(p->get_at(0), "filament settings").stop.exit_hop_mm;
    } catch (const std::exception &) {
        // a bad characterization is reported by create() at the export
    }
    auto force = [&](const std::string &key, const std::string &one) {
        ConfigOption *opt = config.optptr(key);
        if (opt == nullptr || opt->is_nil()) return;   // missing, or a filament override not set
        std::string v = one;
        if (opt->is_vector())
            for (size_t i = 1; i < static_cast<const ConfigOptionVectorBase *>(opt)->size(); ++i) v += "," + one;
        const std::string old = opt->serialize();
        if (old == v) return;
        config.set_deserialize_strict(key, v);
        changed.push_back(key + " " + old + " -> " + v);
    };
    const std::vector<std::string> &retract_keys = print_config_def.extruder_retract_keys();
    for (const auto &kv : takeover_table()) {
        force(kv.first, kv.second);
        if (std::binary_search(retract_keys.begin(), retract_keys.end(), kv.first)) force("filament_" + kv.first, kv.second);
    }
    for (const char *key : { "z_hop", "filament_z_hop" }) {
        ConfigOption *base = config.optptr(key);
        auto *opt = dynamic_cast<ConfigOptionVector<double> *>(base);
        if (opt == nullptr || base->is_nil()) continue;
        const std::string old = base->serialize();
        for (double &z : opt->values)
            if (!std::isnan(z) && z < hop) z = hop;
        if (base->serialize() != old) changed.push_back(std::string(key) + " " + old + " -> " + base->serialize());
    }
    if (!changed.empty())
        BOOST_LOG_TRIVIAL(info) << "[SCREWLAW] takeover: " << changed.size() << " setting(s) forced by the law";
    return changed;
}

std::unique_ptr<PelletScrewLaw> PelletScrewLaw::create(const PrintConfig &config)
{
    if (!enabled(config))
        return nullptr;
    std::string path;
    ScrewLaw::LawParams lp;   // the parsers throw on any error
    if (enabled_from_env()) {
        path = std::getenv("GINGER_SCREW_LAW");
        lp = ScrewLaw::LawParams::from_json_file(path);
    } else {
        path = "filament settings (Screw law > Screw characterization)";
        const std::string text = config.screw_law_parameters.values.empty() ? std::string() : config.screw_law_parameters.get_at(0);
        if (text.find_first_not_of(" \t\r\n") == std::string::npos)
            throw Slic3r::RuntimeError("Pellet screw law: the screw characterization is empty (Filament > Screw law)");
        lp = ScrewLaw::LawParams::from_json_text(text, path);
    }
    if (!config.screw_law_restart_scale.values.empty()) lp.knobs.restart_scale = config.screw_law_restart_scale.get_at(0);
    if (!config.screw_law_coast_scale.values.empty())   lp.knobs.coast_scale   = config.screw_law_coast_scale.get_at(0);
    if (!config.screw_law_anchor.values.empty())        lp.knobs.anchor        = config.screw_law_anchor.get_at(0);
    if (!config.screw_law_short_run_min_speed.values.empty())
        lp.knobs.short_run_min_v = config.screw_law_short_run_min_speed.get_at(0);
    if (!(lp.knobs.restart_scale > 0.) || !(lp.knobs.coast_scale > 0.))
        throw Slic3r::RuntimeError("Pellet screw law: the restart / coasting scales must be > 0 (Filament > Screw law)");
    if (!(lp.knobs.anchor >= 0.))
        throw Slic3r::RuntimeError("Pellet screw law: the anchor must be >= 0 (Filament > Screw law)");
    if (!(lp.knobs.short_run_min_v >= 0.))
        throw Slic3r::RuntimeError("Pellet screw law: the short runs minimum speed must be >= 0 (Filament > Screw law)");
    BOOST_LOG_TRIVIAL(info) << "[SCREWLAW] law loaded from " << path << " (" << lp.version << "): knobs k_r " << lp.knobs.kr_0
                            << (lp.knobs.kr_1 != 0. ? " (sloped)" : "") << ", k_e " << lp.knobs.ke_0 << (lp.knobs.ke_1 != 0. ? " (sloped)" : "")
                            << (lp.knobs.ke_wall_set ? ", ke_wall set" : ", ke_wall = k_e") << ", reverse " << lp.stop.reverse_mm3
                            << " mm3 (strappo " << lp.stop.strappo_reverse_mm3 << " mm3, lift at sep " << lp.stop.strappo_lift_at_sep << ", vertical lift " << lp.stop.strappo_lift_vertical << "), k_r_trunc " << lp.short_runs.k_r_trunc << ", q_max " << lp.mach.q_max;
    if (lp.coef.general)
        BOOST_LOG_TRIVIAL(info) << "[SCREWLAW] law_general: anchor <= " << lp.coef.anchor_cap_A << " A, f G1, " << lp.coef.anchor_max_cmd
                                << " mm3 cmd; creep <= " << lp.coef.creep_cap_A << " A; fit_total " << lp.coef.fit_total
                                << "; coast floor min(" << lp.coef.v_floor << ", " << lp.coef.coast_floor_rel << " v); coarse END below "
                                << lp.coef.end_coarse_v << " mm/s (moves >= " << lp.coef.end_seg_min << " mm)"
                                << (lp.knobs.ke_wall_set ? strfmt("; ke_wall %g %+g ln(Q/%g) (fit 157-315 mm3/s; Q held in [%g, %g], 0 = extrapolated)",
                                                                  lp.knobs.ke_wall_0, lp.knobs.ke_wall_1, lp.knobs.q_ref,
                                                                  lp.knobs.ke_wall_q_min, lp.knobs.ke_wall_q_max)
                                                         : std::string());
    if (!config.use_relative_e_distances.value)
        BOOST_LOG_TRIVIAL(warning) << "[SCREWLAW] use_relative_e_distances is off: the screw law requires relative E (M83)";

    if (env_flag("GINGER_SCREW_LAW_SELFTEST")) {
        const int rc = ScrewLaw::self_test(lp, stderr);
        if (rc != 0) {
            BOOST_LOG_TRIVIAL(error) << "[SCREWLAW] SELF-TEST FAILED (law " << path << ")";
            throw Slic3r::RuntimeError("Pellet screw law: SELF-TEST FAILED with " + path + " (see stderr)");
        }
        BOOST_LOG_TRIVIAL(info) << "[SCREWLAW] SELF-TEST OK";
    }

    ScrewLaw::StageConfig cfg;
    cfg.relative_e = config.use_relative_e_distances.value;
    if (!config.nozzle_diameter.values.empty()) cfg.nozzle_d = config.nozzle_diameter.get_at(0);
    s_active_stop_travel_mm = lp.mach.stop_travel_mm;
    s_active_stop_travel_counts_z = lp.mach.stop_travel_counts_z;
    // Settings that would make the law fail silently at the printer: errors before the export starts.
    {
        auto bad = [&](const std::string &msg) {
            throw Slic3r::RuntimeError("Pellet screw law: " + msg + " (or disable Filament > Screw law).");
        };
        if (config.enable_prime_tower.value)
            bad("the prime tower is not supported (single screw): disable it");
        const double z_hop = config.z_hop.values.empty() ? 0. : config.z_hop.get_at(0);
        double hop_max = lp.stop.exit_hop_mm;
        for (const auto &so : lp.stop_by_object) hop_max = std::max(hop_max, so.second.exit_hop_mm);
        if (z_hop <= 0. || z_hop < hop_max)
            bad(strfmt("z_hop is %g mm: the slicer must lift at every stop, set z_hop >= %g mm (3 mm in the tests) in the printer "
                       "or as a filament override", z_hop, std::max(1., hop_max)));
        if (!config.retract_lift_above.values.empty() && config.retract_lift_above.get_at(0) > 0.)
            bad("retract_lift_above must be 0: the slicer must lift at every height");
        if (!config.retract_lift_below.values.empty() && config.retract_lift_below.get_at(0) > 0.)
            bad("retract_lift_below must be 0: the slicer must lift at every height");
        if (!config.retract_restart_extra.values.empty() && config.retract_restart_extra.get_at(0) != 0.)
            bad("retract_restart_extra must be 0: the extra length after a travel is a second injection on top of the law's anchor");
    }
    if (!config.printable_area.values.empty()) {   // bounding box of the printable area: the stop exit stays inside
        cfg.bed_min[0] = cfg.bed_min[1] = 1e9; cfg.bed_max[0] = cfg.bed_max[1] = -1e9;
        for (const Vec2d &pt : config.printable_area.values)
            for (int c = 0; c < 2; ++c) { cfg.bed_min[c] = std::min(cfg.bed_min[c], pt[c]); cfg.bed_max[c] = std::max(cfg.bed_max[c], pt[c]); }
    }
    // Planner limits: kplanner.LIMITS (the timing reference), see StageConfig. Z / extruder limits from the JSON.
    ScrewLaw::StageMode mode = ScrewLaw::StageMode::Emit;
    if (env_flag("GINGER_SCREW_LAW_DRY"))      mode = ScrewLaw::StageMode::Dry;
    if (env_flag("GINGER_SCREW_LAW_ANNOTATE")) mode = ScrewLaw::StageMode::Annotate;
    const bool dump = env_flag("GINGER_SCREW_LAW_DUMP");
    BOOST_LOG_TRIVIAL(info) << "[SCREWLAW] mode " << ScrewLaw::stage_mode_name(mode) << (dump ? ", dump" : "");
    fprintf(stderr, "[SCREWLAW] law %s (%s), mode %s%s\n", path.c_str(), lp.version.c_str(), ScrewLaw::stage_mode_name(mode),
            dump ? ", dump" : "");
    return std::make_unique<PelletScrewLaw>(std::move(lp), cfg, mode, dump);
}
#endif // SCREWLAW_STANDALONE

double PelletScrewLaw::active_stop_travel_mm() { return s_active_stop_travel_mm; }
bool   PelletScrewLaw::active_stop_travel_counts_z() { return s_active_stop_travel_counts_z; }

PelletScrewLaw::PelletScrewLaw(ScrewLaw::LawParams lp, ScrewLaw::StageConfig cfg, ScrewLaw::StageMode mode, bool dump)
    : m_lp(std::move(lp)), m_cfg(cfg), m_mode(mode), m_dump(dump)
{
    m_base_restart_scale = m_lp.knobs.restart_scale;
    m_base_coast_scale   = m_lp.knobs.coast_scale;
    m_base_anchor        = m_lp.knobs.anchor;
    m_f       = m_cfg.init_f;
    m_accel   = std::min(m_lp.mach.travel_acc_default, m_cfg.max_accel);
    m_accel_raw = m_lp.mach.travel_acc_default;
    m_scv     = m_cfg.scv;
    m_rel_e   = m_cfg.relative_e;
    m_emit_f  = m_f;
    m_emit_accel = m_accel_raw;
    if (!m_rel_e && m_mode == ScrewLaw::StageMode::Emit)
        throw Slic3r::RuntimeError("Pellet screw law: absolute E distances are not supported: enable use_relative_e_distances (M83) in the printer profile");
    if (!m_rel_e) {
        m_passthrough = m_stats.absolute_e = true;
        SL_LOG_WARN("[SCREWLAW] absolute E (use_relative_e_distances off): the screw law needs relative E, the stage stays in pass-through");
    }
}

void PelletScrewLaw::log_line(const std::string &s) const
{
    SL_LOG_INFO("[SCREWLAW] " << s);
}

// kp2.parse: cruise limit v and acceleration a of a move (m.e, m.f, m.accel set by the caller).
void PelletScrewLaw::kinematics(ScrewLaw::Move &m, double dx, double dy, double dz, double L_xy, bool is_arc) const
{
    const double L = std::sqrt(L_xy * L_xy + dz * dz), e = m.e;
    m.plan = true;
    double v = m.f / 60.0;
    if (L > 1e-9) {
        double a = m.accel;
        v = std::min(v, m_cfg.max_velocity);
        if (std::abs(dz) > 1e-9) {
            v = std::min(v, m_lp.mach.z_max_v * L / std::abs(dz));
            a = std::min(a, m_lp.mach.z_max_a * L / std::abs(dz));
        }
        if (std::abs(e) > 1e-9) {
            v = std::min(v, m_cfg.e_max_v * L / std::abs(e));
            a = std::min(a, m_lp.mach.e_acc * L / std::abs(e));
        }
        m.L = L; m.L_xy = L_xy; m.v = v; m.a = a; m.epm = e / L;
        if (is_arc) { m.dir[0] = dx; m.dir[1] = dy; m.dir[2] = dz; const double c = std::sqrt(dx * dx + dy * dy + dz * dz); if (c > 0) for (double &d : m.dir) d /= c; }
        else { m.dir[0] = dx / L; m.dir[1] = dy / L; m.dir[2] = dz / L; }
    } else {
        m.eonly = true;
        m.L = std::abs(e); m.v = std::min(v, m_cfg.e_max_v); m.a = m_lp.mach.e_acc; m.epm = 0.;
    }
}

// ------------------------------------------------------------------------------------- C1 parser
void PelletScrewLaw::parse(const std::string &g)
{
    using namespace ScrewLaw;
    m_moves.clear();
    const char *base = g.data();
    const size_t n = g.size();
    size_t pos = 0;
    while (pos < n) {
        Move m;
        m.begin = pos;
        const void *nl = std::memchr(base + pos, '\n', n - pos);
        size_t line_end = nl ? size_t(static_cast<const char*>(nl) - base) : n;   // index of '\n' or n
        size_t content_end = line_end;
        if (nl) {
            if (content_end > pos && base[content_end - 1] == '\r') { --content_end; m.eol = 2; }
            else m.eol = 1;
        }
        m.len = content_end - pos;
        pos = nl ? line_end + 1 : n;

        m.f = m_f; m.accel = m_accel; m.accel_raw = m_accel_raw; m.scv = m_scv; m.role = m_role; m.layer = m_layer;
        m.line = m_line_base + m_moves.size(); m.rel_xyz = m_rel_xyz; m.obj = m_obj;
        for (int k = 0; k < 3; ++k) m.p0[k] = m.p1[k] = m_pos[k];
        ++m_stats.lines;

        const char *p = base + m.begin, *end = base + m.begin + m.len;
        while (p < end && sl_space(*p)) ++p;
        if (p == end) { ++m_stats.empty; m_moves.push_back(m); continue; }
        if (*p == ';') {
            ++m_stats.comments;
            if (sl_starts(p, end, ";LAYER_CHANGE")) {
                ++m_layer; m_layer_tags = true; ++m_stats.layers; m.layer = m_layer;
            } else if (sl_starts(p, end, ";TYPE:")) {
                std::string role(p + 6, end);
                auto it = std::find(m_roles.begin(), m_roles.end(), role);
                if (it == m_roles.end()) { m_roles.push_back(role); it = m_roles.end() - 1; }
                m_role = int(it - m_roles.begin()); m.role = m_role;
            } else if (sl_starts(p, end, ";PAUSE_PRINT") || sl_starts(p, end, ";COLOR_CHANGE")) {
                mark_pause(m);   // Orca's tag before the machine pause / filament change G-code
            } else if (sl_starts(p, end, "; printing object ")) {
                std::string name(p + 18, end);
                auto it = std::find(m_objects.begin(), m_objects.end(), name);
                if (it == m_objects.end()) { m_objects.push_back(name); it = m_objects.end() - 1; }
                m_obj = int(it - m_objects.begin()); m.obj = m_obj;
            } else if (sl_starts(p, end, "; stop printing object")) {
                m_obj = -1; m.obj = -1;
            } else if (sl_starts(p, end, ";_ERS_PATH")) {   // slicer tag before a closed loop (GCode::extrude_loop)
                const std::string t(p, end);
                const size_t k = t.find("side=");
                if (t.find("loop=1") != std::string::npos && k != std::string::npos && k + 5 < t.size() && (t[k + 5] == 'L' || t[k + 5] == 'R'))
                    m.path_side = t[k + 5];
            } else if (sl_starts(p, end, ";WIPE_START")) {
                if (m_stats.in_retracts + m_stats.in_fw_retracts + m_stats.in_wipes == 0)
                    m_first_bad_input = strfmt("wipe (;WIPE_START) at layer %d (Z %.3f), stage line %zu", m_layer, m_pos[2], m.line + 1);
                ++m_stats.in_wipes;
            }
            m_moves.push_back(m);
            continue;
        }
        if (m_passthrough) { m_moves.push_back(m); continue; }

        // command word
        const char *w = p;
        while (p < end && !sl_space(*p) && *p != ';') ++p;
        const size_t wl = size_t(p - w);
        const char c0 = sl_upper(*w);
        bool classic = (c0 == 'G' || c0 == 'M' || c0 == 'T') && wl >= 2;
        for (size_t i = 1; classic && i < wl; ++i) classic = (w[i] >= '0' && w[i] <= '9') || w[i] == '.';
        if (!classic) {
            // Klipper extended command / macro: zero time
            if (sl_starts(w, end, "SET_VELOCITY_LIMIT") && wl == 18) {
                double v;
                bool any = false;
                if (sl_param(p, end, "ACCEL", v)) { m_accel = std::min(v, m_cfg.max_accel); m_accel_raw = v; m.sets_accel = any = true; }
                if (sl_param(p, end, "SQUARE_CORNER_VELOCITY", v)) { m_scv = v; any = true; }
                if (sl_param(p, end, "VELOCITY", v)) { m_cfg.max_velocity = v; any = true; }
                m.type = any ? MoveType::Accel : MoveType::Other;
                m.accel = m_accel; m.accel_raw = m_accel_raw; m.scv = m_scv;
                ++m_stats.known;
            } else {
                ++m_stats.macros;
                std::string word(w, wl);
                for (char &ch : word) ch = sl_upper(ch);
                if (!m_model_on && (word == "START_PRINT" || word.find("PURGE") != std::string::npos))
                    m_origin_idx = long(m_moves.size());   // first-stop origin, resolved to a time after move_time()
                if (word == "PAUSE" || word == "M600")
                    mark_pause(m);
            }
            m_moves.push_back(m);
            continue;
        }
        double code = 0.;
        {
            const char *q = w + 1;
            if (!sl_num(q, w + wl, code)) code = -1.;
        }
        Words wd;
        sl_words(p, end, wd);
        if (c0 == 'T') {
            ++m_stats.unsupported;   // tool change: single extruder only
            m_moves.push_back(m);
            continue;
        }
        if (c0 == 'M') {
            const int mc = int(code);
            switch (mc) {
            case 82:
                m_passthrough = m_stats.absolute_e = true;
                SL_LOG_WARN("[SCREWLAW] M82 (absolute E) at line " << (m_line_base + m_moves.size() + 1)
                            << ": the screw law needs relative E, the stage stays in pass-through for the rest of the file");
                ++m_stats.unsupported;
                break;
            case 83: m_rel_e = true; ++m_stats.known; break;
            case 204: {
                // Klipper M204: S, otherwise min(P, T) when both are given
                double a = -1.;
                if (wd.has('S')) a = wd.get('S');
                else if (wd.has('P') && wd.has('T')) a = std::min(wd.get('P'), wd.get('T'));
                if (a > 0.) {
                    m_accel = std::min(a, m_cfg.max_accel); m_accel_raw = a;
                    m.type = MoveType::Accel; m.accel = m_accel; m.accel_raw = a; m.sets_accel = true;
                }
                ++m_stats.known;
                break;
            }
            case 220: case 221:
                ++m_stats.unsupported;   // speed / extrusion factor: the timing and E would be wrong if != 100
                break;
            case 0: case 1: case 25: case 600: case 601:
                mark_pause(m);           // pause / filament change: a long stop of unknown length
                ++m_stats.known;
                break;
            case 17: case 18: case 73: case 84: case 104: case 105: case 106: case 107: case 109: case 117: case 118:
            case 140: case 141: case 190: case 191: case 201: case 203: case 205: case 300: case 400: case 486:
            case 900: case 1002:
                ++m_stats.known;
                break;
            default: ++m_stats.unknown; break;
            }
            m_moves.push_back(m);
            continue;
        }
        // G codes
        const int gc = int(code);
        const bool frac = code != double(gc);
        if (frac) { ++m_stats.unknown; m_moves.push_back(m); continue; }
        switch (gc) {
        case 0: case 1: case 2: case 3: {
            const bool is_arc = gc >= 2;
            double np[3] = { m_pos[0], m_pos[1], m_pos[2] };
            const char ax[3] = { 'X', 'Y', 'Z' };
            for (int k = 0; k < 3; ++k)
                if (wd.has(ax[k])) np[k] = m_rel_xyz ? m_pos[k] + wd.get(ax[k]) : wd.get(ax[k]);
            const double e = wd.has('E') ? wd.get('E') : 0.;   // relative (M83, or G91 as in Klipper)
            if (wd.has('F')) m_f = wd.get('F');
            m.f = m_f;
            m.motion = true; m.has_f = wd.has('F');
            const double dx = np[0] - m_pos[0], dy = np[1] - m_pos[1], dz = np[2] - m_pos[2];
            double L_xy = std::sqrt(dx * dx + dy * dy);
            if (is_arc) {
                m.arc = true;
                ++m_stats.unsupported;
                if (wd.has('I') || wd.has('J')) {
                    const double cx = m_pos[0] + (wd.has('I') ? wd.get('I') : 0.), cy = m_pos[1] + (wd.has('J') ? wd.get('J') : 0.);
                    const double r  = std::hypot(m_pos[0] - cx, m_pos[1] - cy);
                    const double a0 = std::atan2(m_pos[1] - cy, m_pos[0] - cx), a1 = std::atan2(np[1] - cy, np[0] - cx);
                    double sweep = gc == 2 ? a0 - a1 : a1 - a0;
                    const double two_pi = 2.0 * 3.14159265358979323846;
                    while (sweep <= 1e-12) sweep += two_pi;
                    L_xy = r * sweep;
                }
            }
            const double L = std::sqrt(L_xy * L_xy + dz * dz);
            for (int k = 0; k < 3; ++k) { m.p0[k] = m_pos[k]; m.p1[k] = np[k]; }
            for (int k = 0; k < 3; ++k) m_pos[k] = np[k];
            m.e = e;
            if (L < 1e-9 && std::abs(e) < 1e-9) {   // F only / no displacement (kp2 skips it)
                ++m_stats.no_motion_g1; ++m_stats.known;
                m_moves.push_back(m);
                continue;
            }
            ++m_stats.known;
            // A Z move below Z_STOP_EPS is not a stop (a Z rewritten to the height the head is already at, e.g. the
            // layer change of a spiral vase layer after a ramp written with 3 decimals): it stays a travel.
            constexpr double Z_STOP_EPS = 0.005;
            if (e < -1e-9)                                 m.type = MoveType::Retract;
            else if (std::abs(dz) > Z_STOP_EPS && e <= 1e-9) m.type = MoveType::ZMove;
            else if (L < 1e-9)                             m.type = MoveType::EOnly;
            else if (e > 1e-9)                           { m.type = MoveType::Extrude; m_pause_in_gap = false; }
            else                                           m.type = MoveType::Travel;
            if (m.type == MoveType::Retract) {
                if (m_stats.in_retracts + m_stats.in_fw_retracts + m_stats.in_wipes == 0)
                    m_first_bad_input = strfmt("retraction (E < 0) at layer %d (Z %.3f), stage line %zu: \"%s\"", m_layer, m_pos[2], m.line + 1,
                                               std::string(base + m.begin, std::min<size_t>(m.len, 60)).c_str());
                ++m_stats.in_retracts;
            }
            // kp2.parse: cruise limit v and acceleration a of the move
            kinematics(m, dx, dy, dz, L_xy, is_arc);
            if (!m_layer_tags && m.type == MoveType::Extrude && np[2] > m_layer_z + 1e-6) {   // layers from Z (no tags)
                ++m_layer; m_layer_z = np[2];
            }
            m.layer = m_layer;
            break;
        }
        case 4: {
            double t = 0.;
            if (wd.has('P')) t = wd.get('P') / 1000.0;
            else if (wd.has('S')) t = wd.get('S');
            m.type = MoveType::Dwell; m.plan = true; m.dwell = std::max(0.0, t);
            ++m_stats.known;
            break;
        }
        case 10: case 11:
            // firmware retraction: not modelled (profile constraint use_firmware_retraction = 0); G10 = a stop
            if (gc == 10) m.type = MoveType::Retract;
            if (m_stats.in_retracts + m_stats.in_fw_retracts + m_stats.in_wipes == 0)
                m_first_bad_input = strfmt("firmware retraction (G%d) at layer %d (Z %.3f), stage line %zu", gc, m_layer, m_pos[2], m.line + 1);
            ++m_stats.in_fw_retracts;
            ++m_stats.unsupported;
            break;
        case 28: {
            const char ax[3] = { 'X', 'Y', 'Z' };
            const bool all = !(wd.has('X') || wd.has('Y') || wd.has('Z'));
            for (int k = 0; k < 3; ++k) if (all || wd.has(ax[k])) m_pos[k] = 0.;
            for (int k = 0; k < 3; ++k) m.p1[k] = m_pos[k];
            ++m_stats.unsupported;
            break;
        }
        case 20: ++m_stats.unsupported; break;   // inches: not supported
        case 17: case 18: case 19: case 21: ++m_stats.known; break;
        case 90: m_rel_xyz = false; ++m_stats.known; break;
        case 91: m_rel_xyz = true;  ++m_stats.known; break;
        case 92: {
            const char ax[3] = { 'X', 'Y', 'Z' };
            for (int k = 0; k < 3; ++k) if (wd.has(ax[k])) m_pos[k] = wd.get(ax[k]);
            for (int k = 0; k < 3; ++k) m.p1[k] = m_pos[k];
            ++m_stats.known;
            break;
        }
        default: ++m_stats.unknown; break;
        }
        m_moves.push_back(m);
    }
    for (const Move &m : m_moves) ++m_stats.moves[size_t(m.type)];
}

// ------------------------------------------------------------------------------------- C2 timing
// kp2.simulate(klipper=True) with the lookahead spanning the chunk boundary. The planner runs over the unsettled
// tail of the previous chunk (m_carry, re-timed here) + this chunk, the end of the chunk treated provisionally as
// a full stop (v = 0). A move is SETTLED when its timing cannot change whatever comes next: the backward pass
// run once with end speed 0 and once without an end constraint gives the same junction speeds up to it. Only
// settled moves are integrated in the model and reported; the unsettled tail (the last deceleration distance,
// none after a G4 / an extrude-only move) is carried to the next chunk and re-timed there. So the timing equals
// the one of the whole file in one pass, except the very end of the print (a real stop).
void PelletScrewLaw::move_time()
{
    using namespace ScrewLaw;
    std::vector<Carry> old = std::move(m_carry);
    m_carry.clear();
    m_pre.clear();
    m_settled.assign(m_moves.size(), 1);
    m_first_unsettled = m_moves.size();
    struct P { Move *m; bool chunk; size_t idx; };
    std::vector<P> plan;
    plan.reserve(old.size() + m_moves.size());
    for (size_t i = 0; i < old.size(); ++i) plan.push_back({ &old[i].m, false, i });
    for (size_t i = 0; i < m_moves.size(); ++i)
        if (m_moves[i].plan) plan.push_back({ &m_moves[i], true, i });
    const size_t n = plan.size();
    std::vector<double> lo(n + 1, 0.0);
    lo[0] = old.empty() ? 0.0 : m_carry_v0;   // entry speed of the first carried move (settled)
    for (size_t k = 1; k < n; ++k) lo[k] = sl_junction(*plan[k - 1].m, *plan[k].m, m_lp.mach.icv);
    std::vector<double> hi = lo;
    const bool tail_free = n > 0 && !(plan[n - 1].m->type == MoveType::Dwell || plan[n - 1].m->eonly || plan[n - 1].m->arc);
    hi[n] = tail_free ? std::numeric_limits<double>::infinity() : 0.0;
    auto passes = [&](std::vector<double> &vend) {
        for (size_t kk = n; kk-- > 0;) {
            const Move &m = *plan[kk].m;
            if (m.type == MoveType::Dwell) continue;
            vend[kk] = std::min(vend[kk], std::sqrt(vend[kk + 1] * vend[kk + 1] + 2 * m.a * m.L));
        }
        for (size_t k = 0; k < n; ++k) {
            const Move &m = *plan[k].m;
            if (m.type == MoveType::Dwell) continue;
            vend[k + 1] = std::min(vend[k + 1], std::sqrt(vend[k] * vend[k] + 2 * m.a * m.L));
        }
    };
    passes(lo);
    size_t k_c = n;   // first unsettled plan move
    if (tail_free) {
        passes(hi);
        for (size_t j = 1; j <= n; ++j)
            if (lo[j] != hi[j]) { k_c = j - 1; break; }
    }
    auto time_one = [&](Move &m, size_t k, double &t) {
        m.t0 = t;
        if (m.type == MoveType::Dwell) { t += m.dwell; m.t1 = t; return; }
        const double v0 = lo[k], v1 = lo[k + 1], a = m.a, L = m.L;
        double vc = m.v;
        double la = std::max(0.0, (vc * vc - v0 * v0) / (2 * a)), ld = std::max(0.0, (vc * vc - v1 * v1) / (2 * a));
        if (la + ld > L) {
            const double vp = std::sqrt(std::max(0.0, (2 * a * L + v0 * v0 + v1 * v1) / 2));
            vc = vp;
            la = std::max(0.0, (vp * vp - v0 * v0) / (2 * a)); ld = L - la;
        }
        const double ta = (vc - v0) / a, td = (vc - v1) / a, tc = vc > 0 ? (L - la - ld) / vc : 0.0;
        m.v0 = v0; m.v1 = v1; m.vc = vc; m.la = la; m.ld = ld; m.ta = ta; m.tc = std::max(0.0, tc); m.td = td;
        t += ta + m.tc + td;
        m.t1 = t;
    };
    double t = m_t_settled;
    size_t k = 0;
    for (; k < old.size(); ++k) time_one(old[k].m, k, t);   // the carried moves precede the chunk
    for (size_t i = 0; i < m_moves.size(); ++i) {
        Move &m = m_moves[i];
        if (!m.plan) { m.t0 = m.t1 = t; continue; }
        if (k == k_c) m_first_unsettled = i;
        time_one(m, k, t);
        ++k;
    }
    if (k_c < old.size()) m_first_unsettled = 0;
    for (size_t i = m_first_unsettled; i < m_moves.size(); ++i) m_settled[i] = 0;
    // settled carried moves: integrated first by analyse(); the new unsettled tail goes to m_carry
    for (size_t j = 0; j < n; ++j) {
        const P &p = plan[j];
        if (j < k_c) {
            if (!p.chunk) m_pre.push_back(old[p.idx]);
            if (m_timing_sink) m_timing_sink(p.chunk ? p.m->line : old[p.idx].gline, p.m->type, p.m->t0, p.m->t1);
        } else {
            Carry c;
            if (p.chunk) { c.m = *p.m; c.gline = p.m->line; c.chunk_idx = p.idx; }
            else         { c = old[p.idx]; c.chunk_idx = size_t(-1); }
            m_carry.push_back(std::move(c));
        }
    }
    m_t_settled = k_c < n ? plan[k_c].m->t0 : t;
    m_carry_v0  = k_c < n ? lo[k_c] : 0.0;
    m_stats.carried += m_carry.size();
    m_stats.t_total = t;
    m_t_last = t;
}

// ------------------------------------------------------------------------------------- C2 runs
void PelletScrewLaw::find_runs()
{
    using namespace ScrewLaw;
    m_runs.clear();
    const double stop_xy = m_lp.mach.stop_travel_mm;
    bool in_run = false;   // a run of THIS chunk is open
    Run cur;
    auto close = [&]() {
        // v, A of the first and of the last mm (whole moves until >= 1 mm), v = commanded F
        auto va = [&](bool from_start, double &v, double &A) {
            double sL = 0., sE = 0., sT = 0.;
            const size_t lo = cur.first, hi = cur.last;
            for (size_t c = 0; c <= hi - lo; ++c) {
                const Move &m = m_moves[from_start ? lo + c : hi - c];
                if (m.type != MoveType::Extrude) continue;
                sL += m.L; sE += m.e; sT += m.f > 0 ? m.L / (m.f / 60.0) : 0.;
                if (sL >= 1.0) break;
            }
            A = sL > 0 ? sE / sL : 0.;
            v = sT > 0 ? sL / sT : 0.;
        };
        va(true, cur.v_start, cur.A_start);
        va(false, cur.v_end, cur.A_end);
        cur.layer = m_moves[cur.first].layer;
        m_runs.push_back(cur);
        in_run = false;
    };
    // spiral vase: the previous chunk left its last run open; its continuation is the first run of this chunk
    const bool was_open = m_run_open;
    bool first_run = true;
    m_run_open = false;
    auto broken = [&](size_t i) {   // an open run cannot get its END any more (its chunk is emitted)
        const std::string what = strfmt("a run left open across the layer change (spiral vase) is followed by a stop at layer %d "
                                        "(stage line %zu): its END is missing", m_moves[i].layer, m_moves[i].line + 1);
        if (m_mode == StageMode::Emit) fail("internal: " + what, nullptr);
        SL_LOG_WARN("[SCREWLAW] " << what);
    };
    for (size_t i = 0; i < m_moves.size(); ++i) {
        const Move &m = m_moves[i];
        if (m.type == MoveType::Extrude) {
            if (!(in_run && !m_gap_stop)) {
                const bool joined = first_run && was_open && m_gap_open && !m_gap_stop;
                if (in_run) close();
                else if (joined) ++m_stats.chunk_joins;
                else if (m_gap_open && !m_gap_stop) ++m_stats.chunk_splits;   // previous chunk ended in a run, no stop since
                if (first_run && was_open && !joined) broken(i);
                first_run = false;
                cur = Run();
                cur.first = i;
                cur.open_start = joined;
                in_run = true;
            }
            cur.last = i;
            cur.L += m.L;
            cur.arc |= m.arc;
            m_gap_open = true; m_gap_stop = false; m_gap_xy = 0.; m_gap_z = false;
            continue;
        }
        if (!m_gap_open || m_gap_stop) continue;
        switch (m.type) {
        case MoveType::Travel:
            m_gap_xy += m.L_xy;
            if (m_gap_xy >= stop_xy && m_gap_z) {   // stop_travel_counts_z: reached after a Z move (lift, layer change)
                m_gap_stop = true; ++m_stats.stop_z;
            } else if (m_gap_xy >= stop_xy) {   // a stop with no Z move before the travel: the head travels at layer height
                m_gap_stop = true; ++m_stats.stop_travel;
                if (m_first_bad_gap.empty())
                    m_first_bad_gap = strfmt("travel of %.1f mm at layer height after a run (layer %d, Z %.3f, X %.3f Y %.3f, "
                                             "stage line %zu)", m_gap_xy, m.layer, m.p0[2], m.p0[0], m.p0[1], m.line + 1);
            }
            break;
        case MoveType::EOnly:
            // > 0.05 mm3: Orca leaves zero-length end segments with E ~0.002 (bar stool, 20/10), not an injection
            if (m.e > 0.05) {
                ++m_stats.gap_eonly;
                if (m_first_bad_gap.empty())
                    m_first_bad_gap = strfmt("extrude-only move E %.5f between two runs (layer %d, Z %.3f, stage line %zu)", m.e,
                                             m.layer, m.p0[2], m.line + 1);
            }
            break;
        case MoveType::ZMove:
            if (m_lp.mach.stop_travel_counts_z) {   // a Z travel is a stop only through its length, as an XY travel
                m_gap_xy += m.L_xy + std::abs(m.p1[2] - m.p0[2]);
                m_gap_z = true;
                if (m_gap_xy < stop_xy) break;
            }
            m_gap_stop = true; ++m_stats.stop_z;
            break;
        case MoveType::Dwell:   m_gap_stop = true; ++m_stats.stop_dwell; break;
        case MoveType::Retract: m_gap_stop = true; ++m_stats.stop_retract; break;
        default: break;
        }
    }
    if (in_run) {
        // no stop after the last extrusion of the chunk and the caller says the next chunk goes on with it: left open
        cur.open_end = m_run_continues && !m_gap_stop;
        m_run_open = cur.open_end;
        close();
    } else if (first_run && was_open) {   // no extrusion in this chunk: still open unless a stop came
        if (m_gap_stop) broken(m_moves.empty() ? 0 : m_moves.size() - 1);
        else m_run_open = true;
    }
}

// ------------------------------------------------------------------------------------- C2 model
void PelletScrewLaw::integrate(const ScrewLaw::Move &m, ScrewLaw::ModelState &st, long long &grid)
{
    using namespace ScrewLaw;
    if (!m_model_on || !m.plan || !(m.t1 > m.t0)) return;
    const double dt = m_lp.mach.sim_dt, eta = m_lp.mach.eta;
    const double q_eonly = m.eonly ? m.e / (m.t1 - m.t0) : 0.;
    for (;;) {
        const double ti = double(grid) * dt;
        if (ti >= m.t1) break;
        double q = 0.;
        if (m.type == MoveType::Dwell) q = 0.;
        else if (m.eonly)              q = q_eonly;
        else                           q = m.epm * sl_speed_at(m, ti - m.t0);
        ScrewLaw::step(m_lp.model, st, eta * std::max(0.0, q), dt);   // negative flow = screw stopped
        ++grid;
        ++m_stats.model_steps;
    }
}

const std::vector<ScrewLaw::Segment> &PelletScrewLaw::end_design(double v, double A, double k_c, double &L_end)
{
    const auto key = std::make_tuple(v, A, k_c);
    auto it = m_end_cache.find(key);
    if (it != m_end_cache.end()) { ++m_stats.end_cache_hits; L_end = it->second.first; return it->second.second; }
    ++m_stats.end_cache_misses;
    if (m_end_cache.size() > 512) m_end_cache.clear();   // bounded memory (a design is ~10-20 kB)
    std::vector<ScrewLaw::Segment> segs = ScrewLaw::design_end(v, A, m_lp, nullptr, k_c);
    const double L = ScrewLaw::seg_length(segs);
    auto res = m_end_cache.emplace(key, std::make_pair(L, std::move(segs)));
    L_end = L;
    return res.first->second.second;
}

// Short runs slowed down (Knobs::short_run_min_v). The restart and the END last about a fixed time, so their length shrinks
// with the speed: a run too short for both at the slicer speeds gets them whole under a speed cap. The cap is the largest
// whole mm/s between the minimum and the run's top speed whose plan is full (restart at min(v, cap), END at min(v_e, cap)),
// every candidate checked with the same deficits, restart and END design as the emission; when not even the minimum gives a
// full plan the cap is the minimum and the law cuts the END as before. The cap only lowers: moves the slicer already prints
// slower (bridges, overhangs, layer-time slowdown) keep their speed. The search starts from top x L / (restart + END) (lengths
// ~ speed) and gallops from there: the END designs hardly ever repeat (A varies run to run: 31 cache hits on 18k runs), so
// every candidate costs a design.
double PelletScrewLaw::short_run_cap(double v, double A, double v_e, double A_e, double L, const ScrewLaw::ModelState &st,
                                     double comp, bool wall)
{
    using namespace ScrewLaw;
    const double v_min = m_lp.knobs.short_run_min_v, top = std::max(v, v_e);
    if (!(v_min > 0.) || !(top > v_min) || !(v > 0.) || !(v_e > 0.))
        return 0.;
    const double eta = m_lp.mach.eta;
    auto full_at = [&](double cap, double *need) {
        const double vk = std::min(v, cap), vek = std::min(v_e, cap);
        double G1 = 0., D2 = 0.;
        ScrewLaw::deficits(m_lp.model, eta * A * vk, st, G1, D2);
        const RestartParams prm = ScrewLaw::restart_params(vk, A, m_lp);
        const double G1c = G1 + (comp > 0. ? comp / prm.f : 0.);
        double L_end = 0.;
        const std::vector<Segment> &end = end_design(vek, A_e, m_lp.knobs.k_e(vek, A_e, eta, wall), L_end);
        const PlannedRun pr = ScrewLaw::plan_run(vk, A, L, G1c, D2, m_lp, wall, &end);
        if (need != nullptr) *need = pr.L_fast + pr.L_end;
        return pr.plan == RunPlan::Full;
    };
    double need = 0.;
    if (full_at(top, &need))
        return 0.;
    ++m_stats.short_slowed;
    const int lo = int(std::ceil(v_min - 1e-9));     // lowest whole mm/s allowed
    const int hi = int(std::ceil(top - 1e-9)) - 1;   // highest whole mm/s below the run's top speed
    if (hi < lo) {
        ++m_stats.short_at_min;
        return v_min;
    }
    // good: a cap checked full (-1 = none yet); bad: a cap checked not full (hi + 1 = no cap)
    int good = -1, bad = hi + 1, step = 1;
    const int s0 = std::clamp(need > 0. ? int(std::floor(top * L / need)) : lo, lo, hi);
    if (full_at(double(s0), nullptr)) {
        good = s0;
        while (good < hi) {
            const int t = std::min(hi, good + step);
            if (full_at(double(t), nullptr)) { good = t; step *= 2; }
            else                             { bad = t; break; }
        }
    } else {
        bad = s0;
        while (bad > lo) {
            const int t = std::max(lo, bad - step);
            if (full_at(double(t), nullptr)) { good = t; break; }
            bad = t; step *= 2;
        }
    }
    if (good < 0) {
        ++m_stats.short_at_min;
        return v_min;
    }
    while (bad - good > 1) {
        const int mid = (good + bad) / 2;
        if (full_at(double(mid), nullptr)) good = mid;
        else                               bad = mid;
    }
    return double(good);
}

void PelletScrewLaw::analyse(std::vector<std::pair<size_t, std::string>> *notes)
{
    using namespace ScrewLaw;
    const double eta = m_lp.mach.eta, dt = m_lp.mach.sim_dt;
    // the tail of the previous chunk, settled now
    for (const Carry &c : m_pre) {
        integrate(c.m, m_st, m_grid);
        if (c.last_ext) m_prev_run_end_t = c.m.t1;
    }
    size_t r = 0;
    double L_fast_cur = 0.;
    for (size_t i = 0; i < m_moves.size(); ++i) {
        const Move &m = m_moves[i];
        if (r < m_runs.size() && m_runs[r].first == i && m_runs[r].open_start)
            L_fast_cur = 0.;   // continuation of an open run (spiral vase): no restart
        else if (r < m_runs.size() && m_runs[r].first == i) {
            // ---------------- restart
            const Run &run = m_runs[r];
            ++m_stats.runs;
            const double v = run.v_start, A = run.A_start, Q = eta * A * v;
            const bool first = !m_model_on;
            const bool provisional = !m_settled[i];
            if (provisional) ++m_stats.provisional;
            double t_stop;
            ModelState st = m_st;
            if (first) {
                const double t_gc = m.t0 - m_t_origin;
                t_stop = m_lp.mach.first_stop_s + t_gc;
                m_stats.first_stop_s = t_stop; m_stats.first_stop_gcode_s = t_gc;
                m_st = st = ScrewLaw::state_after_stop(m_lp, Q, t_stop, dt);
                // first grid point at or after the run start (kp2.timeline: samples t_i >= t0 of the move)
                m_grid = (long long)std::ceil(m.t0 / dt);
                while (m_grid > 0 && double(m_grid - 1) * dt >= m.t0) --m_grid;
                while (double(m_grid) * dt < m.t0) ++m_grid;
                m_model_on = true;
                log_line(strfmt("first stop %.2f s, assumed: steady state at the Q of the first run (%.1f mm3/s), END taper, "
                                "then machine.first_stop_s %.2f s (START macro) + %.2f s of G-code before the first extrusion "
                                "(from the %s)", t_stop, Q, m_lp.mach.first_stop_s, t_gc,
                                m_origin_seen ? "last START_PRINT / *PURGE* line" : "stage start"));
            } else {
                t_stop = m.t0 - m_prev_run_end_t;
                ++m_stats.stops;
                if (provisional) {   // state through the unsettled moves before it, provisional timing (copy)
                    long long g = m_grid;
                    for (size_t j = m_first_unsettled; j < i; ++j) integrate(m_moves[j], st, g);
                }
            }
            const bool over = !flow_ok(Q) || !flow_ok(eta * run.A_end * run.v_end);
            if (over) ++m_stats.over_flow;
            if (run.arc) ++m_stats.unsupported_runs;
            double G1 = 0., D2 = 0.;
            ScrewLaw::deficits(m_lp.model, Q, st, G1, D2);
            const bool wall = run.layer >= 2;
            std::string plan_s = "none", gen_s;
            double L_fast = 0., L_end = 0.;
            if (v > 0. && A > 0.) {
                const double k_c = m_lp.knobs.k_e(v, A, eta, wall);
                const std::vector<Segment> &end = end_design(v, A, k_c, L_end);
                PlannedRun pr = ScrewLaw::plan_run(v, A, run.L, G1, D2, m_lp, wall, &end);
                L_fast = pr.L_fast; L_end = pr.L_end;
                plan_s = run_plan_name(pr.plan);
                if (m_lp.coef.general)
                    gen_s = strfmt(" x_s=%.4f x_s_by=%s e_c=%.4f fit=%d", pr.rinfo.x_s, pr.rinfo.x_s_by, pr.rinfo.e_c, pr.rinfo.fit ? 1 : 0);
                switch (pr.plan) {
                case RunPlan::Full:         ++m_stats.full; break;
                case RunPlan::FastEndTrunc: ++m_stats.fast_end_trunc; break;
                case RunPlan::FastTrunc:    ++m_stats.fast_trunc; break;
                }
            } else
                ++m_stats.bad_runs;
            L_fast_cur = L_fast;
            if (notes != nullptr || m_dump) {
                std::string s = strfmt(";_ERS_LAW restart v=%.3f A=%.4f t_stop=%.3f G1=%.4f D2=%.4f V=%.4f V2=%.4f L_run=%.3f plan=%s "
                                       "L_fast=%.3f L_end=%.3f layer=%d", v, A, t_stop, G1, D2, st.V, st.V2, run.L, plan_s.c_str(),
                                       L_fast, L_end, run.layer);
                s += gen_s;
                if (first) s += " first_stop=assumed";
                if (provisional) s += " timing=provisional";
                if (over) s += " over_flow=1";
                if (run.arc) s += " unsupported=arc";
                if (m_dump) log_line(s.substr(1));
                if (notes != nullptr) notes->emplace_back(i, std::move(s));
            }
        }
        if (!m_model_on && m.plan && (m.type == MoveType::EOnly || m.type == MoveType::Retract)) ++m_stats.pre_first_e;
        if (m_settled[i]) integrate(m, m_st, m_grid);
        if (r < m_runs.size() && m_runs[r].last == i && m_runs[r].open_end)
            ++r;   // goes on in the next chunk (spiral vase): no END here
        else if (r < m_runs.size() && m_runs[r].last == i) {
            // ---------------- end
            const Run &run = m_runs[r];
            ++m_stats.ends;
            m_prev_run_end_t = m.t1;   // provisional if the move is unsettled: updated when re-timed (last_ext)
            for (Carry &c : m_carry) c.last_ext = c.chunk_idx == i;
            if (notes != nullptr || m_dump) {
                std::string s = strfmt(";_ERS_LAW end v=%.3f A=%.4f L_avail=%.3f", run.v_end, run.A_end, std::max(0.0, run.L - L_fast_cur));
                if (m_lp.coef.general && run.v_end > 0. && run.A_end > 0.) {   // the coast floor and why the END coast stops
                    double L_e = 0.;
                    const std::vector<Segment> &en = end_design(run.v_end, run.A_end, m_lp.knobs.k_e(run.v_end, run.A_end, eta, run.layer >= 2), L_e);
                    s += strfmt(" v_floor=%.3f coast_stop=%s", ScrewLaw::v_floor_eff(run.v_end, m_lp), ScrewLaw::end_stop_reason(en, run.v_end, m_lp));
                }
                if (m_dump) log_line(s.substr(1));
                if (notes != nullptr) notes->emplace_back(i + 1, std::move(s));
            }
            ++r;
        }
    }
}

// ------------------------------------------------------------------------------------- C3/C4 emitter
//
// Emission design (MVP_DESIGN sec. 2.1, 2.4, 2.5):
// - The chunk is parsed (input moves M), the runs found on the input; then the output is written line by line.
//   Lines outside the law are copied verbatim (the slice of the input). Before a verbatim move the stream state
//   it relies on is restored when the law changed it: modal F (only for G0-G3 lines without F, "G1 F<orig> ;_ERS_F")
//   and ACCEL ("SET_VELOCITY_LIMIT ACCEL=<orig> ;_ERS_ACC"; since 2026-11-08 the law moves keep the input ACCEL, so this
//   only follows the input's own ACCEL changes).
// - A run = its extrusion moves (path, arc length s from 0 to L) + the lines between them (in-run lines: comments,
//   short travels, fan...). The law segments (merge_standing of plan_run) are laid along the ORIGINAL path: the
//   restart from s = 0, the END over the last L_end mm; a segment crossing a vertex is split there (same F, E
//   proportional to the length, per-segment error diffusion of the 5-decimal E) and the in-run lines between the
//   two original moves are copied at the vertex. Standing segments (L < l_stand) are E-only moves at the current
//   point (G4 if their E rounds to 0). Original moves entirely outside the law blocks are copied verbatim; an
//   original move cut by a block boundary keeps its E/mm on the outside part (";_ERS_SPLIT", F of the original).
// - Plan (policy B, plan_run) with the real G1/D2 of the model state at the restart, the END designed from the
//   last mm (v_end, A_end) with k_e (ke_wall on layers >= 2). Full plans: the slow tail is cut at
//   tail_max = min(L - L_end, s of the first original move whose F differs from v by more than tail_speed_tol);
//   if the law's step-down after the cut does not fit (restart + END > L), tail_max is lowered by the excess
//   until it fits ("tail fit", the same loop in compare_slicer.py); if 64 such steps do not converge (the length is a step
//   function of tail_max), tail_max is lowered by one tail segment (v * 0.1 s) at a time ("tail fit fallback").
// - END then pause: with the reverse (layers >= 2, stop.reverse_mm3 > 0) "G1 E-V F ;_ERS_REV" sized to
//   stop.reverse_time_s at the extruder acceleration, then "G4 P<rest> ;_ERS_PAUSE" (total machine.pause_s;
//   longer only if the reverse does not fit, logged). eta V (delivered) is added to the NEXT restart in print order:
//   G1' = G1 + eta V / f, f = k_r c_f. fast_trunc: no END, no pause.
// - The model is integrated on the EMITTED moves: they are collected (m_piece) and timed with move_time() (the
//   lookahead carried across pieces / chunks as in C2) before every restart; the state at a restart integrates
//   the unsettled tail provisionally (end of the piece = stop, as the C2 chunk tail). A screw reverse is a
//   negative screw flow = screw stopped (law_tuned / v63), its volume comes back through the compensation.

struct PelletScrewLaw::Out {
    const std::string *g = nullptr;
    std::string s;
    const char *eol = "\n";
    bool   open = false;      // the last verbatim line had no line end
    size_t lines = 0;         // lines written in this chunk
    void put(const std::string &t)
    {
        if (open) { s += eol; open = false; }
        s += t; s += eol; ++lines;
    }
    void verbatim(const ScrewLaw::Move &m)
    {
        if (open) { s += eol; open = false; }
        s.append(*g, m.begin, m.len + m.eol);
        if (m.eol == 0) open = true;
        ++lines;
    }
};

struct PelletScrewLaw::Path {
    const std::vector<ScrewLaw::Move> *M = nullptr;
    std::vector<size_t> P;    // input indices of the extrusion moves of the run
    std::vector<double> S;    // S[k] = arc length at the start of P[k]; S.back() = run length
    size_t k = 0;             // current path move
    double s = 0.;            // current arc length
    double cuts[2] { 0., 0. };// block boundaries (end of the restart, start of the END), after snap()
    const ScrewLaw::Move &cur() const { return (*M)[P[k]]; }
    // A law / block boundary closer than SNAP to a vertex is moved onto it: no sub-0.05 um piece (its E/mm could not
    // be written accurately with 5-decimal E). Changes a segment length by <= 2 * SNAP (= 1e-4 mm).
    static constexpr double SNAP = 5e-5;
    double snap(double sv) const
    {
        auto it = std::lower_bound(S.begin(), S.end(), sv);
        double best = sv, dbest = SNAP;
        if (it != S.end() && *it - sv < dbest) { best = *it; dbest = *it - sv; }
        if (it != S.begin() && sv - *(it - 1) < dbest) best = *(it - 1);
        return std::min(std::max(best, 0.), S.back());
    }
    // Decimals of a point at arc length b inside move kk: 4, more when it is closer than 0.071 mm to a vertex or a block
    // boundary, so that the short piece next to it keeps its length (hence its E/mm and its flow) within 0.1 %
    int decimals(size_t kk, double b) const
    {
        if (b <= S[kk] + 1e-12 || b >= S[kk + 1] - 1e-12) return 4;   // a vertex (input coordinates, <= 4 decimals)
        double dmin = std::min(b - S[kk], S[kk + 1] - b);
        for (double c : cuts) if (std::abs(c - b) > 1e-12) dmin = std::min(dmin, std::abs(c - b));
        if (dmin >= 0.071) return 4;
        return std::min(9, std::max(5, int(std::ceil(std::log10(710. / std::max(dmin, 1e-12))))));
    }
    void point(size_t kk, double sa, double out[3]) const
    {
        const ScrewLaw::Move &m = (*M)[P[kk]];
        if (sa >= S[kk + 1]) { for (int c = 0; c < 3; ++c) out[c] = m.p1[c]; return; }
        const double t = m.L > 0 ? (sa - S[kk]) / m.L : 0.;
        for (int c = 0; c < 3; ++c) out[c] = m.p0[c] + t * (m.p1[c] - m.p0[c]);
    }
};

namespace {
double sl_round(double x, int dec)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%.*f", dec, x);
    return std::strtod(buf, nullptr);
}
// "%g" (6 significant digits, as Python's :g of the generators) for ACCEL values
std::string sl_g(double x) { return strfmt("%g", x); }
// shortest round-trip decimal of an input value (F / ACCEL restored as the input wrote them), never an exponent
std::string sl_short(double x)
{
    char buf[64];
    for (int p = 0; p <= 12; ++p) {
        snprintf(buf, sizeof(buf), "%.*f", p, x);
        if (std::strtod(buf, nullptr) == x) return buf;
    }
    snprintf(buf, sizeof(buf), "%.12f", x);
    return buf;
}
} // namespace

void PelletScrewLaw::log_cli(const std::string &s) const
{
    SL_LOG_INFO("[SCREWLAW] " << s);
#ifndef SCREWLAW_STANDALONE
    fprintf(stderr, "[SCREWLAW] %s\n", s.c_str());
    fflush(stderr);
#endif
}

void PelletScrewLaw::fail(const std::string &what, const ScrewLaw::Run *run) const
{
    (void)run;   // the location is in the message
    const std::string msg = "Pellet screw law: " + what;
    SL_LOG_ERROR("[SCREWLAW] " << msg);
    throw Slic3r::RuntimeError(msg);
}

void PelletScrewLaw::input_guardrails()
{
    const size_t n = m_stats.in_retracts + m_stats.in_fw_retracts + m_stats.in_wipes;
    if (n == 0) return;
    const std::string what = strfmt("the input G-code contains %zu retraction(s) (E < 0), %zu firmware retraction(s) (G10/G11) "
                                    "and %zu wipe(s); first: %s", m_stats.in_retracts, m_stats.in_fw_retracts, m_stats.in_wipes,
                                    m_first_bad_input.c_str());
    if (m_mode == ScrewLaw::StageMode::Emit)
        fail("set retraction_length = 0, wipe = off (and z_hop >= 3, Normal Lift) in the profile; the law handles the stop. (" +
             what + ")", nullptr);
    if (!m_warned_input) {
        m_warned_input = true;
        SL_LOG_WARN("[SCREWLAW] " << what << " - EMIT mode would fail: set retraction_length = 0, wipe = off (and z_hop >= 3, "
                    "Normal Lift) in the profile");
    }
}

// Gaps between runs (stampa A sA1, 2026-10-18): a stop by XY travel without a Z move before it means the slicer did not
// lift (z_hop 0, slope / spiral lift, skipped retraction): after the END and the exit the head would travel at layer
// height dragging the strand and the bead. An extrude-only move with E > 0 in a gap (retract_restart_extra) is a second
// injection on top of the anchor. Emit: error; Dry / Annotate: warning once.
void PelletScrewLaw::gap_guardrails()
{
    if (m_stats.stop_travel == 0 && m_stats.gap_eonly == 0) return;
    const std::string what = strfmt("%zu stop(s) by a travel at layer height (no Z lift) and %zu extrude-only move(s) between "
                                    "runs; first: %s", m_stats.stop_travel, m_stats.gap_eonly, m_first_bad_gap.c_str());
    if (m_mode == ScrewLaw::StageMode::Emit)
        fail("the slicer must lift (Normal lift, z_hop > 0) at every stop and must not extrude between runs "
             "(retract_restart_extra = 0). (" + what + ")", nullptr);
    if (!m_warned_gap) {
        m_warned_gap = true;
        SL_LOG_WARN("[SCREWLAW] " << what << " - EMIT mode would fail");
    }
}

// Parameter Sweep of the screw-law knobs (GCode, calib.hpp): ";_ERS_SWEEP default" restores the filament scales,
// ";_ERS_SWEEP [obj=N] screw_law_restart_scale=v | screw_law_coast_scale=v | screw_law_anchor=v" sets the scale
// (absolute, x the knob) or the anchor (mm3, 0 = formula) for the runs that follow in print order; other keys are ignored.
void PelletScrewLaw::sweep_tag(const char *p, const char *end)
{
    const std::string s(p, end);
    if (s.find("default") != std::string::npos) {
        m_lp.knobs.restart_scale = m_base_restart_scale;
        m_lp.knobs.coast_scale   = m_base_coast_scale;
        m_lp.knobs.anchor        = m_base_anchor;
        return;
    }
    static const char *keys[3] = { "screw_law_restart_scale=", "screw_law_coast_scale=", "screw_law_anchor=" };
    double *knob[3] = { &m_lp.knobs.restart_scale, &m_lp.knobs.coast_scale, &m_lp.knobs.anchor };
    for (int i = 0; i < 3; ++i) {
        const size_t k = s.find(keys[i]);
        if (k == std::string::npos) continue;
        const double v = std::strtod(s.c_str() + k + std::strlen(keys[i]), nullptr);
        if (!(i == 2 ? v >= 0. : v > 0.)) continue;
        *knob[i] = v;
    }
}

// Print pause / filament change: timed as a dwell of machine.pause_assumed_s (a STOP of unknown, long duration), the line
// itself stays verbatim. One per gap (Orca's tag and the pause command that follows it count once).
void PelletScrewLaw::mark_pause(ScrewLaw::Move &m)
{
    if (m_pause_in_gap) return;
    m_pause_in_gap = true;
    m.type = ScrewLaw::MoveType::Dwell; m.plan = true; m.dwell = m_lp.mach.pause_assumed_s;
    ++m_stats.user_pauses;
    if (m_stats.user_pauses == 1)
        SL_LOG_WARN("[SCREWLAW] print pause / filament change at layer " << m.layer << " (stage line " << m.line + 1
                    << "): timed as a stop of " << m_lp.mach.pause_assumed_s << " s (machine.pause_assumed_s), the real length is unknown");
}

void PelletScrewLaw::push_move(ScrewLaw::Move &&mv, const char *what)
{
    using namespace ScrewLaw;
    const MachineParams &mp = m_lp.mach;
    if (mv.plan && mv.type != MoveType::Dwell) {
        auto where = [&]() { return strfmt(" (%s, output line %zu, layer %d, Z %.3f, X %.3f Y %.3f)", what, mv.line + 1, mv.layer,
                                           mv.p1[2], mv.p1[0], mv.p1[1]); };
        if (mv.e < -1e-9 && mv.type != MoveType::Retract)
            fail("negative E on an emitted move" + where(), nullptr);
        if (mv.e < -1e-9 && std::strcmp(what, "screw reverse") != 0 && std::strcmp(what, "strappo reverse") != 0)
            fail(strfmt("negative E %.5f on an emitted move other than the screw reverse", mv.e) + where(), nullptr);
        if (mv.eonly && mv.e > mp.max_extrude_only_e + 1e-9)
            fail(strfmt("extrude-only move E %.3f mm > machine.max_extrude_only_e %.1f (Klipper max_extrude_only_distance)",
                        mv.e, mp.max_extrude_only_e) + where() + "; raise both only if the printer allows it", nullptr);
        if (!mv.eonly && mv.e > 1e-9 && mv.L > 0. && mv.e / mv.L > mp.max_cross_section + 1e-9)
            fail(strfmt("emitted move with E/L %.2f mm2 > machine.max_cross_section %.1f (Klipper max_extrude_cross_section)",
                        mv.e / mv.L, mp.max_cross_section) + where(), nullptr);
    }
    m_piece.push_back(std::move(mv));
}

// The G0-G3 line writes a Z word (also when Z does not change for the parser, e.g. "G1 X.. Y.. Z<layer Z>").
static bool line_sets_z(const std::string &g, const ScrewLaw::Move &m)
{
    for (size_t i = m.begin + 1, e = m.begin + m.len; i < e && g[i] != ';'; ++i)
        if ((g[i] == 'Z' || g[i] == 'z') && (g[i - 1] == ' ' || g[i - 1] == '\t')) return true;
    return false;
}

void PelletScrewLaw::put_verbatim(Out &o, const ScrewLaw::Move &m, bool origin)
{
    using namespace ScrewLaw;
    if (m_gap_skip && m.motion) { ++m_stats.gap_skipped; return; }   // replaced by the strappo travel + landing (put_strappo)
    if (m.type == MoveType::Other && m.len > 11 && o.g->compare(m.begin, 11, ";_ERS_SWEEP") == 0)
        sweep_tag(o.g->data() + m.begin + 11, o.g->data() + m.begin + m.len);   // knobs of the runs that follow
    if (m.motion && !m.has_f && m_emit_f != m.f) {
        o.put("G1 F" + sl_short(m.f) + " ;_ERS_F");
        m_emit_f = m.f;
        ++m_stats.f_restores;
    }
    if (m.plan && !m.eonly && m.type != MoveType::Dwell && m_emit_accel != m.accel_raw)
        put_accel(o, m.accel_raw);
    if (m_exit_lifted && m.motion && m.plan && !m.eonly) {   // after a stop exit (put_exit)
        if (m.type == MoveType::Extrude)
            exit_down(o);                                    // (an extrusion always opens a run: defensive)
        else if (m.p1[2] != m.p0[2] || line_sets_z(*o.g, m))
            m_exit_lifted = false;                           // the slicer moves Z itself: its Z is the real one again
        else
            ++m_stats.exit_lifted_moves;                     // flat input move: done at the exit height
    }
    const size_t line = m_out_line + o.lines;
    o.verbatim(m);
    if (m.motion && m.has_f) m_emit_f = m.f;
    if (m.sets_accel) m_emit_accel = m.accel_raw;
    for (int c = 0; c < 3; ++c) m_epos[c] = m.p1[c];   // p1 = position after every line (G92 / G28 included)
    if (m_exit_lifted) m_epos[2] = m_exit_zhop;        // the input Z is the layer Z, the head is still at the exit height
    if (m.plan || origin) {
        Move c = m;
        c.line = line;
        c.origin = origin;
        c.run_end = false;
        push_move(std::move(c), "input line");
    }
}

void PelletScrewLaw::put_accel(Out &o, double acc_raw)
{
    o.put("SET_VELOCITY_LIMIT ACCEL=" + sl_short(acc_raw) + " ;_ERS_ACC");
    m_emit_accel = acc_raw;
    ++m_stats.accel_lines;
}

// One moving piece of a law segment (or the outside part of a split input move): p1 already the exact target.
// The law never changes the acceleration (2026-11-08): every piece runs at the input ACCEL of the move it replaces,
// the law ramps are feedrate profiles only.
void PelletScrewLaw::put_law_move(Out &o, const ScrewLaw::Move &ref, const double p1[3], bool z, int dec, long long e_units,
                                  double F, const std::string &tag, bool split)
{
    using namespace ScrewLaw;
    if (m_emit_accel != ref.accel_raw) put_accel(o, ref.accel_raw);
    Move mv;
    mv.type = e_units > 0 ? MoveType::Extrude : MoveType::Travel;
    mv.motion = mv.has_f = true;
    mv.role = ref.role; mv.layer = ref.layer; mv.scv = ref.scv;
    mv.accel_raw = ref.accel_raw; mv.accel = std::min(ref.accel_raw, m_cfg.max_accel);
    for (int c = 0; c < 3; ++c) mv.p0[c] = m_epos[c];
    mv.p1[0] = sl_round(p1[0], dec); mv.p1[1] = sl_round(p1[1], dec); mv.p1[2] = z ? sl_round(p1[2], dec) : m_epos[2];
    mv.e = double(e_units) * 1e-5;
    std::string s = strfmt("G1 X%.*f Y%.*f", dec, p1[0], dec, p1[1]);
    if (z) s += strfmt(" Z%.*f", dec, p1[2]);
    if (e_units != 0) s += strfmt(" E%.5f", mv.e);
    if (split) {
        mv.f = ref.f;
        s += " F" + sl_short(ref.f) + " ;" + tag;
    } else {
        s += strfmt(" F%.2f", F);
        mv.f = sl_round(F, 2);
        s += " ;" + tag;
    }
    const size_t line = m_out_line + o.lines;
    o.put(s);
    m_emit_f = mv.f;
    const double dx = mv.p1[0] - mv.p0[0], dy = mv.p1[1] - mv.p0[1], dz = mv.p1[2] - mv.p0[2];
    kinematics(mv, dx, dy, dz, std::sqrt(dx * dx + dy * dy), false);
    mv.line = line;
    for (int c = 0; c < 3; ++c) m_epos[c] = mv.p1[c];
    if (dec > 4) ++m_stats.fine_xy;
    if (split) ++m_stats.split_lines; else ++m_stats.law_lines;
    m_stats.E_runs_out += mv.e;
    push_move(std::move(mv), split ? "split input move" : "law move");
}

// Standing law piece: E-only move (G4 if E rounds to 0).
void PelletScrewLaw::put_standing(Out &o, const ScrewLaw::Move &ref, double E, double dt, const std::string &tag)
{
    using namespace ScrewLaw;
    Move mv;
    mv.role = ref.role; mv.layer = ref.layer; mv.scv = ref.scv;
    mv.accel_raw = m_emit_accel; mv.accel = std::min(m_emit_accel, m_cfg.max_accel);
    for (int c = 0; c < 3; ++c) mv.p0[c] = mv.p1[c] = m_epos[c];
    const long long eu = std::llround(E * 1e5);
    const size_t line = m_out_line + o.lines;
    if (eu > 0) {
        const double F = 60. * E / dt;
        o.put(strfmt("G1 E%.5f F%.2f ;", double(eu) * 1e-5, F) + tag);
        mv.type = MoveType::EOnly; mv.motion = mv.has_f = true;
        mv.e = double(eu) * 1e-5; mv.f = sl_round(F, 2);
        m_emit_f = mv.f;
        kinematics(mv, 0., 0., 0., 0., false);
        m_stats.E_runs_out += mv.e;
    } else {
        const int P = std::max(1, int(std::lround(dt * 1000.)));
        o.put(strfmt("G4 P%d ;", P) + tag);
        mv.type = MoveType::Dwell; mv.plan = true; mv.dwell = P / 1000.;
    }
    mv.line = line;
    ++m_stats.standing_lines; ++m_stats.law_lines;
    push_move(std::move(mv), "standing law move");
}

// Walk the path from path.s to target: fn(k, a, b) for every part [a, b] inside path move k; the in-run lines
// between two path moves are copied when the walk crosses the vertex.
void PelletScrewLaw::advance(Out &o, Path &path, double target, const std::function<void(size_t, double, double)> &fn)
{
    const size_t n = path.P.size();
    while (path.s < target - 1e-9) {
        const size_t k = path.k;
        if (path.s >= path.S[k + 1] - 1e-9) {
            if (k + 1 >= n) break;   // end of the run (target beyond the path by rounding)
            for (size_t i = path.P[k] + 1; i < path.P[k + 1]; ++i) put_verbatim(o, (*path.M)[i]);
            ++path.k;
            path.s = path.S[path.k];
            continue;
        }
        double b = target;
        if (path.S[k + 1] <= target + 1e-9) b = path.S[k + 1];
        fn(k, path.s, b);
        path.s = b;
    }
}

// Law segments laid along the path from path.s; s_nominal = nominal arc length of the block start (segment ends are
// s_nominal + cumulated L, snapped). Segment E spread over its (snapped) length, 5-decimal error diffusion per segment.
// Vertex snapping: Klipper limits the junction speed at a path vertex with the centripetal bound
// v^2 <= 0.5 d a / tan(turn/2), d = the SHORTER adjoining move; a law boundary a few 0.1 mm from a curve vertex leaves a
// short piece there and the head brakes at every vertex of curved runs (2026-10-31: ~20 mm/s; 2026-11-08 at 200 mm/s with
// the print ACCEL: taper 200 -> 40 mm/s, the head shook at every END start, seamT8c). A boundary between two moving
// Acc / Tail / Taper / Coast segments within d_need = SNAP_MARGIN x 2 v^2 tan(turn/2) / a of a turning vertex (<= SNAP_TURN_MAX
// and half a chord; ~0.4 mm at 200 mm/s and 2500 mm/s2) is moved onto it, and a boundary passed by a moved one collapses
// onto the same vertex; E and time are re-cut from the nominal cumulative E(s) / t(s). Creep / Down (E/mm steps sized on the
// extruder ICV, slow) and straight paths are laid as designed. The re-cut E/mm is an average of neighbouring design steps
// (seamT8j: worst laid junction 19.5 mm3/s against the extruder ICV 30). The restart block end may move onto a vertex
// too (s_max >= 0: the input E/mm part follows, the last segment is extrapolated over the stretch); the END block end is the
// run end and never moves. When the block starts past s_nominal (END cut moved forward) that stretch was laid with the input
// E/mm and the block's E / time over it are dropped; otherwise the block totals are unchanged.
static constexpr double SNAP_TURN_MAX = 1.0, SNAP_TURN_MIN_DEG = 0.5, SNAP_MARGIN = 1.5;

// END speed steps (2026-11-08): the taper / coast segments are constant-F pieces (one per taper step / dt_coast); at the
// print ACCEL Klipper takes each step (up to ~12 mm/s at the coast start) in a few ms and the head knocked 25-40 times a
// second at 150-200 mm/s (seamT8a). Each taper / coast segment is split into pieces whose speed goes linearly from the mean
// with the previous segment to the mean with the next one, steps <= END_DV_MAX; the piece times are scaled so that the
// segment keeps its time, E stays proportional to the length (same E/mm, same ICV steps between segments).
static constexpr double END_DV_MAX = 1.0;

// v_in: the head speed before the block (the input wall), the first segment ramps from it.
static std::vector<ScrewLaw::Segment> smooth_end_steps(const std::vector<ScrewLaw::Segment> &segs, double l_stand, double v_in)
{
    using namespace ScrewLaw;
    auto moving = [&](size_t j) { return segs[j].L >= l_stand && segs[j].dt > 0.; };
    std::vector<Segment> out;
    out.reserve(segs.size());
    for (size_t j = 0; j < segs.size(); ++j) {
        const Segment &q = segs[j];
        if (!moving(j) || (q.kind != SegKind::Taper && q.kind != SegKind::Coast)) { out.push_back(q); continue; }
        const double v  = q.L / q.dt;
        const double va = j > 0 && moving(j - 1) ? 0.5 * (v + segs[j - 1].L / segs[j - 1].dt) : (v_in > 0. ? v_in : v);
        const double vb = j + 1 < segs.size() && moving(j + 1) ? 0.5 * (v + segs[j + 1].L / segs[j + 1].dt) : v;
        const int n = std::clamp(int(std::ceil(std::abs(vb - va) / END_DV_MAX)), 1, std::max(1, int(q.L / (2. * l_stand))));
        if (n == 1) { out.push_back(q); continue; }
        std::vector<double> dts(size_t(n), 0.);
        double tsum = 0.;
        for (int i = 0; i < n; ++i) {
            dts[size_t(i)] = q.L / n / std::max(1e-6, va + (vb - va) * (i + 0.5) / n);
            tsum += dts[size_t(i)];
        }
        for (int i = 0; i < n; ++i) {
            Segment p = q;
            p.L = q.L / n; p.E = q.E / n; p.dt = dts[size_t(i)] * q.dt / tsum;
            out.push_back(p);
        }
    }
    return out;
}

static double turn_deg(const ScrewLaw::Move &a, const ScrewLaw::Move &b)
{
    const double ax = a.p1[0] - a.p0[0], ay = a.p1[1] - a.p0[1], bx = b.p1[0] - b.p0[0], by = b.p1[1] - b.p0[1];
    const double la = std::hypot(ax, ay), lb = std::hypot(bx, by);
    if (la < 1e-9 || lb < 1e-9) return 0.;
    return std::acos(std::clamp((ax * bx + ay * by) / (la * lb), -1., 1.)) * 180. / M_PI;
}

// The inner path vertex nearest to s (within [lo, hi], < SNAP_TURN_MAX and half of its chords) whose Klipper vertex bound at
// speed v needs the pieces next to it to be longer than their distance from s (x SNAP_MARGIN); s itself when there is none.
double PelletScrewLaw::vertex_cut(const Path &path, double s, double v, double lo, double hi) const
{
    const size_t n = path.P.size();
    double best = s, dbest = SNAP_TURN_MAX;
    auto it = std::lower_bound(path.S.begin(), path.S.end(), s);
    for (auto jt = it == path.S.begin() ? it : it - 1; jt != path.S.end() && jt <= it; ++jt) {
        const size_t i = size_t(jt - path.S.begin());
        if (i == 0 || i >= n || *jt < lo - 1e-9 || *jt > hi + 1e-9) continue;   // run start / end: not an inner vertex
        const double d = std::abs(*jt - s);
        const double half = 0.5 * std::min(path.S[i] - path.S[i - 1], path.S[i + 1] - path.S[i]);
        const double turn = turn_deg((*path.M)[path.P[i - 1]], (*path.M)[path.P[i]]);
        if (turn <= SNAP_TURN_MIN_DEG || d >= dbest || d > half) continue;
        if (d <= SNAP_MARGIN * 2. * v * v * std::tan(0.5 * turn * M_PI / 180.) / std::max(1., (*path.M)[path.P[i]].accel)) {
            best = *jt; dbest = d;
        }
    }
    return best;
}

void PelletScrewLaw::lay_block(Out &o, Path &path, const std::vector<ScrewLaw::Segment> &segs_in, double A_ref, bool rampup, double s_nominal,
                               double s_max)
{
    using namespace ScrewLaw;
    const double l_stand = m_lp.mach.l_stand;
    const double v_in = m_run_v_cap > 0. ? std::min(path.cur().f / 60., m_run_v_cap) : path.cur().f / 60.;
    const std::vector<Segment> segs = rampup ? segs_in : smooth_end_steps(segs_in, l_stand, v_in);
    auto smooth = [&](const Segment &q) {
        return q.L >= l_stand && (q.kind == SegKind::Tail || q.kind == SegKind::Coast || q.kind == SegKind::Acc || q.kind == SegKind::Taper);
    };
    // nominal boundaries of the moving segments (cumulative s, E, t) and the snapped ones
    std::vector<double> cs(segs.size(), 0.), ce(segs.size(), 0.), ct(segs.size(), 0.), snapped(segs.size(), 0.);
    {
        double c = s_nominal, e = 0., t = 0.;
        for (size_t j = 0; j < segs.size(); ++j) {
            if (segs[j].L >= l_stand) { c += segs[j].L; e += segs[j].E; t += segs[j].dt; }
            cs[j] = c; ce[j] = e; ct[j] = t; snapped[j] = path.snap(c);
        }
    }
    std::vector<char> vs(segs.size(), 0);   // boundary j moved onto a vertex
    // the block may start past s_nominal (END cut moved onto a vertex): that stretch was laid by lay_plain with the input E/mm,
    // so the block's E and time from s_nominal to s_start are dropped, not crammed into its first piece
    const double s_start = std::max(s_nominal, path.s);
    double lo = s_start;                    // previous boundary as laid
    size_t j_last = segs.size();            // the block end boundary (last moving segment): moves only when s_max >= 0
    for (size_t j = 0; j < segs.size(); ++j) if (segs[j].L >= l_stand) j_last = j;
    for (size_t j = 0; j < segs.size(); ++j) {
        if (segs[j].L < l_stand) continue;
        // a boundary the previous one already passed (moved onto a vertex beyond it) collapses onto that vertex: the
        // pieces next to a vertex must not be shorter than the snap distance (2026-11-08: a 0.25 mm acc piece 0.009 mm
        // short of a 2.8 deg vertex kept its 0.259 mm neighbour, the head braked from ~160 to ~115 mm/s)
        if (j != j_last && cs[j] < lo - 1e-9) { snapped[j] = lo; vs[j] = 1; continue; }
        // the restart block end (s_max >= 0) is followed by the input E/mm part: it may move onto a vertex too (2026-11-08:
        // the 0.1-0.5 mm split pieces there braked the head); the END block ends at the run end and never moves
        const bool inner = j + 1 < segs.size() && j != j_last && smooth(segs[j]) && smooth(segs[j + 1]);
        if (inner || (j == j_last && s_max >= 0. && smooth(segs[j]))) {
            const double v = inner ? std::max(segs[j].L / segs[j].dt, segs[j + 1].L / segs[j + 1].dt) : segs[j].L / segs[j].dt;
            // within [previous boundary, block end): order kept; a boundary on the vertex the previous one already took,
            // or passed by this one, collapses its segment (E and time go to the next one through the cumulatives)
            const double hi = inner ? cs[j_last] - l_stand : s_max;
            const double best = vertex_cut(path, cs[j], v, lo, hi);
            if (best != cs[j] && best != snapped[j]) { snapped[j] = best; vs[j] = 1; ++m_stats.vertex_snaps; }
        }
        lo = snapped[j];
    }
    // cumulative nominal E / t at arc length x (piecewise linear over the moving segments)
    auto cum = [&](double x, const std::vector<double> &cv) {
        double c0 = s_nominal, v0 = 0.;
        for (size_t j = 0; j < segs.size(); ++j) {
            if (segs[j].L < l_stand) continue;
            // the last moving segment is extrapolated when the restart block end moved forward onto a vertex (the stretch
            // was laid with that segment's E and time only: 197 -> 203 mm/s and -3 % E/mm in 56 of 321 seamT8j runs)
            if (x <= cs[j] + 1e-12 || j == j_last)
                return v0 + (cv[j] - v0) * std::clamp((x - c0) / segs[j].L, 0., j == j_last ? 1e9 : 1.);
            c0 = cs[j]; v0 = cv[j];
        }
        return v0;
    };
    double s_prev = s_start;   // start of the next moving segment as laid
    bool prev_vs = s_start > s_nominal + 1e-9;   // that start is a vertex-snapped boundary (re-cut from the cumulatives)
    for (size_t j = 0; j < segs.size(); ++j) {
        const Segment &q0 = segs[j];
        const std::string tag = std::string(rampup ? "_ERS_RAMPUP " : "_ERS_RAMPDOWN ") + seg_kind_name(q0.kind) + " i=" + std::to_string(j);
        if (q0.L < l_stand) { put_standing(o, path.cur(), q0.E, q0.dt, tag); continue; }
        Segment q = q0;
        const double end = snapped[j];
        if (vs[j] || prev_vs) {   // a vertex-snapped end or start: E and time re-cut from the nominal cumulatives
            q.L  = end - s_prev;
            q.E  = cum(end, ce) - cum(s_prev, ce);
            q.dt = cum(end, ct) - cum(s_prev, ct);
        }
        s_prev = end; prev_vs = vs[j] != 0;
        if (q.L <= 1e-9 || q.dt <= 0.) continue;   // collapsed onto a vertex
        const double F = 60. * q.L / q.dt, s0 = path.s, target = end, Ls = target - s0;
        const long long e_tot = std::llround(q.E * 1e5);
        long long e_done = 0;
        advance(o, path, target, [&](size_t k, double a, double b) {
            const double piece = b - a;
            const long long e_cum = b >= target - 1e-9 || Ls <= 0. ? e_tot : std::llround(q.E * ((b - s0) / Ls) * 1e5);
            if (piece < 1e-7) { ++m_stats.tiny_skipped; return; }   // its E goes to the next piece of the segment
            double p1[3];
            path.point(k, b, p1);
            const Move &m = (*path.M)[path.P[k]];
            const bool z = std::abs(m.p1[2] - m.p0[2]) > 1e-9;
            put_law_move(o, m, p1, z, path.decimals(k, b), e_cum - e_done, F,
                         tag + strfmt(" e0=%.5f", A_ref * piece), false);
            e_done = e_cum;
        });
    }
}

// Input E/mm from path.s to target: whole input moves verbatim, cut ones split (E proportional to L).
void PelletScrewLaw::lay_plain(Out &o, Path &path, double target)
{
    using namespace ScrewLaw;
    advance(o, path, target, [&](size_t k, double a, double b) {
        const Move &m = (*path.M)[path.P[k]];
        // a slowed short run: the moves faster than the cap are rewritten at the cap, the slower ones stay as they are
        const bool slowed = m_run_v_cap > 0. && m.f > m_run_v_cap * 60.;
        if (!slowed && a <= path.S[k] + 1e-9 && b >= path.S[k + 1] - 1e-9) {
            put_verbatim(o, m);
            ++m_stats.verbatim_run_moves;
            m_stats.E_runs_out += m.e;
            return;
        }
        const double piece = b - a;
        if (piece < 1e-7) { ++m_stats.tiny_skipped; return; }
        double p1[3];
        path.point(k, b, p1);
        const bool z = std::abs(m.p1[2] - m.p0[2]) > 1e-9;
        const long long e_units = std::llround(m.e * piece / m.L * 1e5);
        if (slowed)
            put_law_move(o, m, p1, z, path.decimals(k, b), e_units, m_run_v_cap * 60., "_ERS_SLOW", false);
        else
            put_law_move(o, m, p1, z, path.decimals(k, b), e_units, m.f, "_ERS_SPLIT", true);
    });
}

void PelletScrewLaw::time_piece()
{
    using namespace ScrewLaw;
    m_moves.swap(m_piece);
    m_piece.clear();
    move_time();
    for (const Move &m : m_moves)
        if (m.origin) { m_t_origin = m.t0; m_origin_seen = true; }
    for (const Carry &c : m_pre) {
        integrate(c.m, m_st, m_grid);
        if (c.m.run_end) m_prev_run_end_t = c.m.t1;
    }
    for (size_t i = 0; i < m_moves.size(); ++i)
        if (m_settled[i]) {
            integrate(m_moves[i], m_st, m_grid);
            if (m_moves[i].run_end) m_prev_run_end_t = m_moves[i].t1;
        }
    m_moves.clear();
}

// ------------------------------------------------------------------------------------- strappo exit (2026-11-12)
// Study ginger-screw-dynamics/studies/2026-11-11_stacco (README s6-s9). A PETG hair is spun, not snapped: lifted at the
// orifice it is fed freely by the cone and never breaks. Leaving the bead AT LAYER HEIGHT and fast roots it at the face
// edge, where it can only be fed through the film under the face: it is choked and breaks (choke.py). Sequence after the
// pause: press (end of the pause) -> wipe forward over the start of the same closed loop -> strappo (lateral offset
// y = s tan theta towards the material side, following the loop) -> eased lift while still following the loop ->
// straight travel at the hop height to above the next run start -> eased descent straight down onto it. The Z velocity is a Hann ramp
// in TIME (dry tests P3/P4 on the G2 #2: no Z vibration above what the XY motion already leaves, against 50-110 um of a
// vertical hop / straight ramp), laid on the XY timing of a local planner (same junctions as the stage planner), with
// every piece's slope below the Kalico Z caps so the XY speed is not touched. stop.strappo_lift_vertical: no eased lift
// along the loop - braking to rest at the layer, one straight G1 Z up at machine.z_max_v, travel, eased landing.
struct PelletScrewLaw::StrappoPlan {
    struct Piece { double p[3]; double F; const char *tag; };
    std::vector<Piece> pieces;
    double press = 0., z0 = 0., z_top = 0., z1 = 0.;
    bool   lands = false;
    double theta = 0., y_sep = 0., s_sep = 0., v_sep = 0., t_total = 0., R_min = 0.;
    double helix_r = 0., helix_deg = 0.;   // helix lift (0 = lift along the loop)
    std::vector<double> t;                 // planned time at the end of each piece (the pieces before the travel)
};

namespace {

// Planner over a short chain of moves (start and end at rest): junctions, passes and trapezoids as move_time.
void sl_plan_chain(std::vector<ScrewLaw::Move> &ch, double icv)
{
    const size_t n = ch.size();
    std::vector<double> v(n + 1, 0.);
    for (size_t k = 1; k < n; ++k) v[k] = sl_junction(ch[k - 1], ch[k], icv);
    for (size_t k = n; k-- > 0;) v[k] = std::min(v[k], std::sqrt(v[k + 1] * v[k + 1] + 2. * ch[k].a * ch[k].L));
    for (size_t k = 0; k < n; ++k) v[k + 1] = std::min(v[k + 1], std::sqrt(v[k] * v[k] + 2. * ch[k].a * ch[k].L));
    double t = 0.;
    for (size_t k = 0; k < n; ++k) {
        ScrewLaw::Move &m = ch[k];
        const double v0 = v[k], v1 = v[k + 1], a = m.a, L = m.L;
        double vc = m.v, la = std::max(0., (vc * vc - v0 * v0) / (2 * a)), ld = std::max(0., (vc * vc - v1 * v1) / (2 * a));
        if (la + ld > L) {
            vc = std::sqrt(std::max(0., (2 * a * L + v0 * v0 + v1 * v1) / 2));
            la = std::max(0., (vc * vc - v0 * v0) / (2 * a)); ld = L - la;
        }
        m.v0 = v0; m.v1 = v1; m.vc = vc; m.la = la; m.ld = ld;
        m.ta = (vc - v0) / a; m.td = (vc - v1) / a; m.tc = vc > 0. ? std::max(0., (L - la - ld) / vc) : 0.;
        m.t0 = t; t += m.ta + m.tc + m.td; m.t1 = t;
    }
}

// distance travelled along a planned move after tau seconds
double sl_s_at(const ScrewLaw::Move &m, double tau)
{
    tau = std::clamp(tau, 0., m.ta + m.tc + m.td);
    if (tau <= m.ta) return m.v0 * tau + 0.5 * m.a * tau * tau;
    if (tau <= m.ta + m.tc) return m.la + m.vc * (tau - m.ta);
    const double u = tau - m.ta - m.tc;
    return m.la + m.vc * m.tc + m.vc * u - 0.5 * m.a * u * u;
}

// Eased Z travel of h: Hann velocity ease-in over T, plateau at V, ease-out over T (as stacco_pattern.eased_z).
struct Ease {
    double h = 0., T = 0., V = 0., hold = 0.;
    Ease(double h_, double T_, double Vmax) : h(std::max(h_, 0.)), T(T_)
    {
        V = std::min(Vmax, std::max(h, 1e-9) / T);
        hold = std::max(0., (h - V * T) / V);
    }
    double dur() const { return 2. * T + hold; }
    double ramp(double t) const { return V / 2. * (t - T / M_PI * std::sin(M_PI * t / T)); }
    double z(double t) const   // 0..h
    {
        if (t <= 0.) return 0.;
        if (t >= dur()) return h;
        if (t <= T) return ramp(t);
        if (t <= T + hold) return ramp(T) + V * (t - T);
        return h - ramp(dur() - t);
    }
    // piece boundaries (time from the start): n per ramp, the plateau in pieces <= dt
    std::vector<double> knots(double dt) const
    {
        const int n = std::max(8, int(std::ceil(T / dt - 1e-9)));
        std::vector<double> k;
        for (int i = 1; i <= n; ++i) k.push_back(T * i / n);
        if (hold > 0.) {
            const int m = std::max(1, int(std::ceil(hold / dt - 1e-9)));
            for (int i = 1; i <= m; ++i) k.push_back(T + hold * i / m);
        }
        for (int i = 1; i <= n; ++i) k.push_back(T + hold + T * i / n);
        return k;
    }
};

// A gap line the strappo exit may replace (motion) or keep (comments, fan).
bool sl_gap_line_ok(const std::string &g, const ScrewLaw::Move &m)
{
    using ScrewLaw::MoveType;
    if (m.motion) return !m.rel_xyz && (m.type == MoveType::Travel || m.type == MoveType::ZMove || !m.plan);
    if (m.type != MoveType::Other) return false;
    size_t i = m.begin;
    const size_t e = m.begin + m.len;
    while (i < e && (g[i] == ' ' || g[i] == '\t')) ++i;
    if (i == e || g[i] == ';') return true;
    auto word = [&](const char *w) {
        const size_t l = std::strlen(w);
        if (e - i < l) return false;
        for (size_t j = 0; j < l; ++j) if (sl_upper(g[i + j]) != w[j]) return false;
        return e - i == l || g[i + l] == ' ' || g[i + l] == '\t' || g[i + l] == ';';
    };
    // zero-time lines Orca writes between objects / for the progress (the strappo travel is laid before them)
    return word("M106") || word("M107") || word("M73") || word("M117") || word("EXCLUDE_OBJECT_START") || word("EXCLUDE_OBJECT_END");
}

} // namespace

bool PelletScrewLaw::plan_strappo(const Out &o, const std::vector<ScrewLaw::Move> &M, const ScrewLaw::Run &run, size_t next_first,
                                  StrappoPlan &xp)
{
    using namespace ScrewLaw;
    const StopParams &sp = m_lp.stop;
    auto fb = [&](const char *why) { ++m_stats.strappo_fallback[why]; return false; };
    if (sp.exit_hop_mm <= 0.) return fb("exit_hop_mm 0");
    // ---- the last closed loop of the run, tagged by the slicer
    size_t tag = size_t(-1);
    for (size_t i = run.last + 1; i-- > 0;) {
        if (M[i].path_side) { tag = i; break; }
        if (i < run.first && M[i].type == MoveType::Extrude) break;
    }
    if (tag == size_t(-1)) return fb("no loop tag");
    size_t ls = tag + 1;
    while (ls <= run.last && M[ls].type != MoveType::Extrude) ++ls;
    if (ls > run.last || ls < run.first) return fb("no loop tag");
    for (size_t i = ls; i <= run.last; ++i)
        if (M[i].plan && M[i].type != MoveType::Extrude) return fb("loop broken");
    std::vector<double> PX { M[ls].p0[0] }, PY { M[ls].p0[1] }, S { 0. };
    for (size_t i = ls; i <= run.last; ++i) {
        const double dx = M[i].p1[0] - PX.back(), dy = M[i].p1[1] - PY.back(), l = std::sqrt(dx * dx + dy * dy);
        if (l < 1e-6) continue;
        PX.push_back(M[i].p1[0]); PY.push_back(M[i].p1[1]); S.push_back(S.back() + l);
    }
    if (S.size() < 3) return fb("loop short");
    const double z0 = m_epos[2], xe = m_epos[0], ye = m_epos[1];
    if (std::hypot(xe - PX[0], ye - PY[0]) > sp.strappo_loop_close_mm) return fb("open path");
    const double L_loop = S.back();
    const double side = M[tag].path_side == 'L' ? 1. : -1.;
    // point + unit tangent of the loop at arc length s (from the seam start)
    auto ahead = [&](double s, double &x, double &y, double &tx, double &ty) {
        s = std::clamp(s, 0., L_loop);
        size_t k = size_t(std::upper_bound(S.begin(), S.end(), s) - S.begin());
        k = std::clamp<size_t>(k, 1, S.size() - 1);
        const double l = S[k] - S[k - 1], u = (s - S[k - 1]) / l;
        tx = (PX[k] - PX[k - 1]) / l; ty = (PY[k] - PY[k - 1]) / l;
        x = PX[k - 1] + u * (PX[k] - PX[k - 1]); y = PY[k - 1] + u * (PY[k] - PY[k - 1]);
    };
    const double tn = std::tan(sp.strappo_deg * M_PI / 180.);
    const double y_sep = sp.strappo_y_sep_mm > 0. ? sp.strappo_y_sep_mm : m_cfg.nozzle_d + 0.05;
    const double y_max = std::max(sp.strappo_y_max_mm, y_sep);
    const double s_sep = y_sep / tn;
    const double acc0 = std::min(m_emit_accel > 0. ? m_emit_accel : M[run.last].accel, m_cfg.max_accel);
    const double v_lift = sp.strappo_lift_speed_mm_s > 0. ? std::min(sp.strappo_lift_speed_mm_s, sp.strappo_speed_mm_s) : sp.strappo_speed_mm_s;
    const double v_sep_max = std::min(sp.strappo_speed_mm_s, std::sqrt(2. * acc0 * s_sep));   // from rest after the pause
    const double s_lift0 = s_sep + std::max(sp.strappo_flat_mm, (v_sep_max * v_sep_max - v_lift * v_lift) / (2. * acc0) + 1.);
    if (s_lift0 + 20. > L_loop) return fb("loop short");
    // strappo_lift_vertical: along the loop (at the layer) until the head is at rest, then straight up
    const bool vertical = sp.strappo_lift_vertical > 0.;
    const double s_rest = s_sep + std::max(sp.strappo_flat_mm, v_sep_max * v_sep_max / (2. * acc0) + 1.);
    if (vertical && s_rest + 5. > L_loop) return fb("loop short");
    // where Z starts: after the braking (s_lift0, the speed switch and the helix start) or, strappo_lift_at_sep, at the
    // separation + strappo_flat_mm while the head still brakes; the lift ramp has its own T / V (the landing keeps ease_*)
    const double s_z0 = sp.strappo_lift_at_sep > 0. ? std::min(s_lift0, s_sep + sp.strappo_flat_mm) : s_lift0;
    const double lift_T = sp.strappo_lift_t_s > 0. ? sp.strappo_lift_t_s : sp.ease_t_s;
    // ---- landing: the gap to the next run in this chunk holds only travels / comments / fan
    bool lands = next_first < M.size();
    if (lands)
        for (size_t i = run.last + 1; i < next_first && lands; ++i)
            if (!sl_gap_line_ok(*o.g, M[i])) lands = false;
    if (next_first < M.size() && !lands) ++m_stats.strappo_fallback["(no landing: gap content)"];
    const double z1 = lands ? M[next_first].p0[2] : z0;
    const double zs = sl_round(z0 - sp.strappo_press_mm, 4);
    const double z_top = sl_round(std::max(z0, z1) + sp.exit_hop_mm, 4);
    const double acc = std::min(m_emit_accel > 0. ? m_emit_accel : M[run.last].accel, m_cfg.max_accel);
    const double scv = M[run.last].scv, icv = m_lp.mach.icv;
    auto mk = [&](const double a[3], const double b[3], double F) {
        Move m;
        m.type = MoveType::Travel; m.motion = m.has_f = true; m.f = F; m.accel = m.accel_raw = acc; m.scv = scv;
        const double dx = b[0] - a[0], dy = b[1] - a[1];
        kinematics(m, dx, dy, 0., std::sqrt(dx * dx + dy * dy), false);   // XY timing (the Z slopes stay below the caps)
        return m;
    };
    // ---- A: wipe, strappo, run-out and lift along the loop; B: the straight travel. Iterate on the A length (the lift
    //      must end before the end of A) and on the Z plateau (lowered when a piece slope would let a Kalico Z cap slow
    //      the XY).
    const double F_A = sp.strappo_speed_mm_s * 60.;
    double F_B = 0.;
    if (lands)
        for (size_t i = run.last + 1; i < next_first; ++i)
            if (M[i].plan && M[i].motion) F_B = std::max(F_B, M[i].f);
    F_B = std::min(F_B > 0. ? F_B : sp.exit_speed_mm_s * 60., m_cfg.max_velocity * 60.);
    double vz_lift = sp.strappo_lift_vz_mm_s > 0. ? sp.strappo_lift_vz_mm_s : sp.ease_vz_mm_s;
    double A_len = vertical ? s_rest : s_lift0 + 0.35 * std::min(v_lift, 250.) + 15.;
    const double F_L = v_lift * 60.;
    const double dest[3] = { lands ? M[next_first].p0[0] : 0., lands ? M[next_first].p0[1] : 0., z1 };
    if (lands && (dest[0] < m_cfg.bed_min[0] || dest[0] > m_cfg.bed_max[0] || dest[1] < m_cfg.bed_min[1] || dest[1] > m_cfg.bed_max[1]))
        return fb("bed");
    // helix lift (strappo_helix_r_max_mm > 0, 2026-11-12): after the strappo the head turns on an arc of at most one turn
    // towards the material side, rising, and leaves it tangent to the travel; the lift ends on the travel line at the lift
    // speed if the arc is shorter than the lift. Verified below (speed, Z steps, distance from the bead, tangency); a
    // stop that fails a check falls back to the lift along the loop.
    bool helix = sp.strappo_helix_r_max_mm > 0. && !vertical;
    double L_mult = 1.08, helix_r = 0., helix_phi = 0.;
    auto helix_fail = [&](const char *why) { ++m_stats.strappo_fallback[std::string("(helix -> loop lift: ") + why + ")"]; helix = false; };
    for (int attempt = 0; attempt < 14; ++attempt) {
        const Ease up(z_top - zs, lift_T, vz_lift), down(z_top - z1, sp.ease_t_s, sp.ease_vz_mm_s);
        const double A_loop = helix ? s_lift0 : A_len;   // the part of A along the loop
        if (A_loop > L_loop - 2.) return fb("loop short");
        // A vertices (loop parameter s)
        std::vector<std::array<double, 3>> A { { xe, ye, zs } };
        std::vector<double> As { 0. };
        std::vector<const char *> Atag { nullptr };
        auto add_A = [&](double s) {
            double x, y, tx, ty;
            ahead(s, x, y, tx, ty);
            const double yo = std::min(y_max, s * tn);
            A.push_back({ x - side * ty * yo, y + side * tx * yo, zs });
            As.push_back(s);
            Atag.push_back(nullptr);
        };
        // vertices: the same grid as the helix exit up to s_lift0 (the room check samples the vertices and is at its limit
        // right after the separation on concentric walls: legs 2026-11-14, 2.83 mm with the helix grid, 2.78 with a grid
        // spread over the longer braking to rest -> 985 "no room"), then the braking to rest of strappo_lift_vertical
        const double A_grid = vertical ? std::min(s_lift0, A_loop) : A_loop;
        const int nA = std::max(2, int(std::ceil(A_grid / sp.strappo_chord_mm)));
        for (int k = 1; k <= nA; ++k) add_A(A_grid * k / nA);
        if (A_loop > A_grid + 1e-6) {
            const int nX = std::max(1, int(std::ceil((A_loop - A_grid) / sp.strappo_chord_mm)));
            for (int k = 1; k <= nX; ++k) add_A(A_grid + (A_loop - A_grid) * k / nX);
        }
        // smallest radius of the loop over A (10 mm windows)
        double R_min = 1e9;
        for (double s = 0.; s + 10. <= A_loop + 1e-9; s += 1.) {
            double x, y, t0x, t0y, t1x, t1y, turn = 0.;
            ahead(s, x, y, t0x, t0y);
            for (double u = s + 0.5; u <= s + 10. + 1e-9; u += 0.5) {
                ahead(u, x, y, t1x, t1y);
                turn += std::abs(std::atan2(t0x * t1y - t0y * t1x, t0x * t1x + t0y * t1y));
                t0x = t1x; t0y = t1y;
            }
            if (turn > 1e-9) R_min = std::min(R_min, 10. / turn);
        }
        // corner seam (R_min below strappo_min_radius_mm) allowed when the separation speed decides; seams above the radius
        // limit keep the plain rule (stool15h 2026-11-13: gating every seam by speed lost 505 good loops, gained ~400 corners)
        const bool by_speed = sp.strappo_v_sep_min_mm_s > 0. && R_min < sp.strappo_min_radius_mm;
        // by speed: the radius floor is lower (the offset path must still be able to follow the loop: R > y_max)
        if (R_min < (by_speed ? std::max(y_max + 1.5, 5.) : sp.strappo_min_radius_mm)) return fb("radius");
        // the offset path must go on along the loop: no step backwards and no jump (a sharp / concave corner folds the
        // offset: flange V13 2026-11-13, R_min 3, the strappo zig-zagged ~5 mm back over the part)
        if (by_speed) {
            const size_t nloop = Atag.size();
            for (size_t k = 1; k < nloop; ++k) {
                if (Atag[k]) break;
                double x, y, tx, ty;
                ahead(0.5 * (As[k - 1] + As[k]), x, y, tx, ty);
                const double dx = A[k][0] - A[k - 1][0], dy = A[k][1] - A[k - 1][1], ds = As[k] - As[k - 1];
                if (dx * tx + dy * ty < 0.2 * ds || std::hypot(dx, dy) > 2. * ds + 0.5) return fb("corner: offset folds");
            }
        }
        double hx = 0., hy = 0., step_deg = 0.;
        if (helix) {
            const double L_need = v_lift * up.dur() * L_mult + 1.;
            const auto &a0 = A[A.size() - 2], &S0 = A.back();
            hx = S0[0] - a0[0]; hy = S0[1] - a0[1];
            const double hn = std::hypot(hx, hy);
            hx /= hn; hy /= hn;
            const double nx = -hy * side, ny = hx * side;   // towards the material side
            const double r_lo = std::max(1.5, v_lift * v_lift / (0.8 * acc)), r_hi = sp.strappo_helix_r_max_mm;
            if (r_lo > r_hi) { helix_fail("radius below the curve limit"); continue; }
            double best_r = 0., best_phi = 0.;
            if (lands) {
                for (double r = r_lo; r <= r_hi + 1e-9; r += 0.05) {
                    const double cx = S0[0] + nx * r, cy = S0[1] + ny * r, dd = std::hypot(dest[0] - cx, dest[1] - cy);
                    if (dd <= r + 1.) continue;
                    // tangent point towards dest for a turn of sign `side` (CCW +1)
                    const double th_t = std::atan2(dest[1] - cy, dest[0] - cx) - side * std::acos(r / dd);
                    double phi = side * (th_t - std::atan2(S0[1] - cy, S0[0] - cx));
                    phi = std::fmod(phi, 2. * M_PI); if (phi <= 1e-6) phi += 2. * M_PI;
                    if (r * phi >= L_need) { best_r = r; best_phi = phi; break; }
                    if (r * phi > best_r * best_phi) { best_r = r; best_phi = phi; }
                }
            } else if (L_need / r_lo <= 2. * M_PI) {
                best_r = r_lo; best_phi = L_need / r_lo;
            } else {
                best_r = std::min(r_hi, L_need / (2. * M_PI)); best_phi = std::min(2. * M_PI, L_need / best_r);
            }
            if (best_r <= 0.) { helix_fail("no tangent to the travel"); continue; }
            helix_r = best_r; helix_phi = best_phi;
            const double cx = S0[0] + nx * best_r, cy = S0[1] + ny * best_r, ux = S0[0] - cx, uy = S0[1] - cy;
            const double dphi = std::min(15. * M_PI / 180., sp.strappo_chord_mm / best_r);
            step_deg = dphi * 180. / M_PI;
            const int n = std::max(4, int(std::ceil(best_phi / dphi - 1e-9)));
            for (int j = 1; j <= n; ++j) {
                const double a = side * best_phi * j / n, c = std::cos(a), s = std::sin(a);
                A.push_back({ cx + ux * c - uy * s, cy + ux * s + uy * c, zs });
                As.push_back(s_lift0 + best_r * best_phi * j / n);
                Atag.push_back("helix");
            }
            // the rest of the lift (and, without a landing, the braking) straight on along the exit tangent
            const double c = std::cos(side * best_phi), s = std::sin(side * best_phi), tx = hx * c - hy * s, ty = hx * s + hy * c;
            double lt = std::max(0., L_need - best_r * best_phi);
            if (!lands) lt += v_lift * v_lift / (2. * acc) + 1.;
            if (lands && lt > 0. && lt > std::hypot(dest[0] - A.back()[0], dest[1] - A.back()[1]) - 2.) { helix_fail("travel too short"); continue; }
            if (lt > 1e-3) {
                A.push_back({ A.back()[0] + tx * lt, A.back()[1] + ty * lt, zs });
                As.push_back(As.back() + lt);
                Atag.push_back("lift-travel");
            }
        }
        for (const auto &p : A)
            if (p[0] < m_cfg.bed_min[0] || p[0] > m_cfg.bed_max[0] || p[1] < m_cfg.bed_min[1] || p[1] > m_cfg.bed_max[1]) {
                if (helix) { helix_fail("bed"); goto next_attempt; }
                return fb("bed");
            }
        {
        // XY plan of A (+ B)
        std::vector<Move> ch;
        for (size_t k = 1; k < A.size(); ++k) ch.push_back(mk(A[k - 1].data(), A[k].data(), !vertical && As[k] > s_lift0 ? F_L : F_A));
        bool hasB = false;
        double FB = F_B;
        double t_up = 0., t_B = 0.;   // strappo_lift_vertical: the straight Z up and the travel, each from rest
        if (lands && std::hypot(dest[0] - A.back()[0], dest[1] - A.back()[1]) > 1e-3) {
            if (vertical) {
                std::vector<Move> chB { mk(A.back().data(), dest, FB) };
                sl_plan_chain(chB, icv);
                t_B = chB.back().t1;
            } else
                ch.push_back(mk(A.back().data(), dest, FB));
            hasB = true;
        }
        sl_plan_chain(ch, icv);   // vertical: A ends at rest (the next move is the straight Z)
        if (by_speed) {   // a corner before the separation brakes the head: the separation must stay fast
            size_t ks = 0;
            while (ks < As.size() && As[ks] < s_sep) ++ks;
            const double vs = ks > 0 && ks <= ch.size() ? ch[ks - 1].v1 : 0.;
            if (vs < sp.strappo_v_sep_min_mm_s) return fb("separation speed");
        }
        // the lift: from the vertex at s_z0 (s_lift0, or the separation with strappo_lift_at_sep), ending before the end of A
        double t_l0 = 0.;
        if (!vertical) {
            size_t kl = 0;
            while (kl < As.size() && As[kl] < s_z0) ++kl;
            if (kl >= As.size()) { if (helix) L_mult *= 1.15; else A_len += 20.; continue; }
            t_l0 = kl == 0 ? 0. : ch[kl - 1].t1;
            const double tA_end = ch[A.size() - 2].t1;
            if (t_l0 + up.dur() > tA_end - 0.01) { if (helix) L_mult *= 1.15; else A_len += 20.; continue; }
        }
        // pieces with Z: an A piece is subdivided where it outlasts ease_piece_s while Z moves
        std::vector<StrappoPlan::Piece> P;
        std::vector<double> Pt;   // plan time at the end of each piece
        std::vector<double> Pa;   // loop arc length at the end of each piece (-1: helix / straight lift, off the loop)
        bool slope_bad = false;
        auto check = [&](const double a[3], const double b[3], const Move &plan_m) {
            const double dz = std::abs(b[2] - a[2]);
            if (dz < 1e-9) return;
            const double L = std::sqrt((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]) + dz * dz);
            const double vmax = std::max({ plan_m.v0, plan_m.vc, plan_m.v1 });
            if (m_lp.mach.z_max_v * L / dz < vmax * (1. - 1e-3)) slope_bad = true;
            if (plan_m.ta + plan_m.td > 1e-9 && m_lp.mach.z_max_a * L / dz < plan_m.a * (1. - 1e-3)) slope_bad = true;
        };
        double prev[3] = { xe, ye, zs };
        double v_zmin = 1e9;   // lowest planned XY speed while Z moves
        if (vertical) {
            // A at the layer (braking to rest along the loop), then ONE straight G1 Z up at machine.z_max_v: Kalico's own
            // trapezoid at max_z_accel
            for (size_t k = 1; k < A.size(); ++k) {
                const double q[3] = { sl_round(A[k][0], 4), sl_round(A[k][1], 4), zs };
                P.push_back({ { q[0], q[1], q[2] }, F_A, As[k] < s_sep ? "wipe" : "strappo" });
                Pt.push_back(ch[k - 1].t1);
                Pa.push_back(As[k]);
                for (int c = 0; c < 3; ++c) prev[c] = q[c];
            }
            const double h = z_top - zs, vz = m_lp.mach.z_max_v, az = m_lp.mach.z_max_a;
            t_up = h >= vz * vz / az ? h / vz + vz / az : 2. * std::sqrt(h / az);
            P.push_back({ { prev[0], prev[1], z_top }, vz * 60., "lift" });
            Pt.push_back(ch.back().t1 + t_up);
            Pa.push_back(-1.);
            prev[2] = z_top;
        }
        for (size_t k = 1; !vertical && k < A.size(); ++k) {
            const Move &m = ch[k - 1];
            const double dur = m.t1 - m.t0;
            const bool zmov = m.t1 > t_l0 + 1e-9 && m.t0 < t_l0 + up.dur() - 1e-9;
            if (zmov) v_zmin = std::min(v_zmin, std::min(m.v0, m.v1) > 0. ? std::min(m.v0, m.v1) : m.vc);
            const int nsub = zmov ? std::max(1, int(std::ceil(dur / sp.ease_piece_s - 1e-9))) : 1;
            for (int j = 1; j <= nsub; ++j) {
                const double tau = dur * j / nsub, f = m.L > 0. ? sl_s_at(m, tau) / m.L : 1.;
                double q[3] = { sl_round(A[k - 1][0] + f * (A[k][0] - A[k - 1][0]), 4), sl_round(A[k - 1][1] + f * (A[k][1] - A[k - 1][1]), 4),
                                sl_round(zs + up.z(m.t0 + tau - t_l0), 4) };
                check(prev, q, m);
                const char *tg = Atag[k] ? (std::strcmp(Atag[k], "lift-travel") == 0 && q[2] >= z_top ? "runout" : Atag[k])
                                         : As[k] < s_sep ? "wipe" : (q[2] > zs ? (q[2] < z_top ? "lift" : "runout") : "strappo");
                P.push_back({ { q[0], q[1], q[2] }, As[k] > s_lift0 ? F_L : F_A, tg });
                Pt.push_back(m.t0 + tau);
                Pa.push_back(Atag[k] ? -1. : As[k - 1] + f * (As[k] - As[k - 1]));
                for (int c = 0; c < 3; ++c) prev[c] = q[c];
            }
        }
        if (std::abs(prev[2] - z_top) > 1e-4) { if (helix) L_mult *= 1.15; else A_len += 20.; continue; }
        if (slope_bad) { vz_lift *= 0.8; if (vz_lift < 1.) return fb("z caps"); continue; }
        // corners allowed: after the separation the low face, still following the loop with its offset, must not come
        // back within y_sep of where the hair is rooted: the wiped part of the loop (s < s_sep) and the seam (last 5 mm).
        // A corner can turn the offset path back towards it; the rest of the path (the loop ahead, a spliced inner wall /
        // infill one spacing away) is the material side the strappo is meant to cross (diag V13 2026-11-13: checking the
        // whole path rejected 1050 stops, the good ones included).
        if (by_speed)
            for (size_t i = 0; i < P.size(); ++i) {
                if (Pa[i] < s_sep + 0.5 || P[i].p[2] >= z0 + 0.5) continue;
                double dmin = 1e9;
                for (size_t j = 1; j < PX.size(); ++j) {
                    if (S[j - 1] > s_sep && S[j] < L_loop - 5.) continue;
                    const double ax = PX[j - 1], ay = PY[j - 1], bx = PX[j] - ax, by = PY[j] - ay, l2 = bx * bx + by * by;
                    const double u = l2 > 0. ? std::clamp(((P[i].p[0] - ax) * bx + (P[i].p[1] - ay) * by) / l2, 0., 1.) : 0.;
                    dmin = std::min(dmin, std::hypot(P[i].p[0] - ax - u * bx, P[i].p[1] - ay - u * by));
                }
                if (dmin < y_sep - 0.05) return fb("corner: back over the bead");
            }
        // checks of the lift: Z velocity steps between pieces (<= 1 mm/s), and for the helix: no XY slowdown while Z
        // moves, the low face never back over the bead it left, tangent to the travel
        {
            double vz_prev = 0., dvz = 0.;
            for (size_t i = 0; i < P.size(); ++i) {
                const double z_a = i ? P[i - 1].p[2] : zs, t_a = i ? Pt[i - 1] : 0., dt = Pt[i] - t_a;
                const double vz = dt > 1e-9 ? (P[i].p[2] - z_a) / dt : 0.;
                dvz = std::max(dvz, std::abs(vz - vz_prev)); vz_prev = vz;
            }
            dvz = std::max(dvz, std::abs(vz_prev));
            const char *bad = !vertical && dvz > 1.0 + 1e-9 ? "Z step" : nullptr;
            if (helix && !bad && v_zmin < 0.95 * v_lift) bad = "XY slowdown";
            if (helix && !bad) {
                for (const StrappoPlan::Piece &q : P) {
                    if ((std::strcmp(q.tag, "helix") && std::strcmp(q.tag, "lift-travel")) || q.p[2] >= z0 + 0.5) continue;
                    double dmin = 1e9;
                    for (size_t j = 1; j < PX.size(); ++j) {
                        const double ax = PX[j - 1], ay = PY[j - 1], bx = PX[j] - ax, by = PY[j] - ay, l2 = bx * bx + by * by;
                        const double u = l2 > 0. ? std::clamp(((q.p[0] - ax) * bx + (q.p[1] - ay) * by) / l2, 0., 1.) : 0.;
                        dmin = std::min(dmin, std::hypot(q.p[0] - ax - u * bx, q.p[1] - ay - u * by));
                    }
                    if (dmin < y_sep - 1e-3) { bad = "back over the bead"; break; }
                }
            }
            if (helix && !bad && hasB) {
                const auto &e0 = A[A.size() - 2], &e1 = A.back();
                const double ax = e1[0] - e0[0], ay = e1[1] - e0[1], bx = dest[0] - e1[0], by = dest[1] - e1[1];
                const double ang = std::abs(std::atan2(ax * by - ay * bx, ax * bx + ay * by)) * 180. / M_PI;
                if (ang > step_deg + 1.) bad = "not tangent to the travel";
            }
            if (bad) {
                if (helix) { helix_fail(bad); continue; }
                return fb(bad);
            }
        }
        // room: no other bead of this layer within the face radius after the separation while the face is still low
        // (< 0.5 mm above the layer: the eased lift needs ~0.16 s, ~30 mm of path, to get there)
        {
            const double lim = sp.strappo_face_r_mm + 0.5 * (m_cfg.nozzle_d + 0.1);
            for (size_t i = 0; i < ls; ++i) {
                const Move &e = M[i];
                if (e.type != MoveType::Extrude || std::abs(e.p1[2] - z0) > 1e-3) continue;
                const double ax = e.p0[0], ay = e.p0[1], bx = e.p1[0] - ax, by = e.p1[1] - ay, l2 = bx * bx + by * by;
                for (const StrappoPlan::Piece &q : P) {
                    if (std::strcmp(q.tag, "wipe") == 0 || q.p[2] >= z0 + 0.5) continue;
                    const double u = l2 > 0. ? std::clamp(((q.p[0] - ax) * bx + (q.p[1] - ay) * by) / l2, 0., 1.) : 0.;
                    if (std::hypot(q.p[0] - ax - u * bx, q.p[1] - ay - u * by) < lim) {
                        if (helix) { helix_fail("no room"); goto next_attempt; }
                        return fb("no room");
                    }
                }
            }
        }
        // travel at the hop height to above the restart point, then the eased descent straight down onto it: a landing
        // laid along the travel kept the face < 0.5 mm above the layer over its last ~30 mm (audit, 2026-11-12); the Z
        // vibration only depends on vz(t), the same Hann ramp (Kalico follows it within max_z_accel: peak pi V / 2T = 68)
        if (hasB) {
            P.push_back({ { dest[0], dest[1], z_top }, FB, "travel" });
            const std::vector<double> kn = down.knots(sp.ease_piece_s);
            double tp = 0., zp = z_top;
            for (size_t j = 0; j < kn.size(); ++j) {
                const double z = j + 1 == kn.size() ? z1 : sl_round(z_top - down.z(kn[j]), 4);
                const double F = std::max(0.6, sl_round((zp - z) / (kn[j] - tp) * 60., 2));
                if (zp - z > 1e-9) P.push_back({ { dest[0], dest[1], z }, F, "land" });
                tp = kn[j]; zp = z;
            }
        }
        xp.pieces = std::move(P);
        xp.t = std::move(Pt);
        xp.press = z0 - zs; xp.z0 = z0; xp.z_top = z_top; xp.z1 = z1; xp.lands = hasB;
        xp.theta = sp.strappo_deg; xp.y_sep = y_sep; xp.s_sep = s_sep; xp.R_min = R_min;
        xp.helix_r = helix ? helix_r : 0.; xp.helix_deg = helix ? helix_phi * 180. / M_PI : 0.;
        size_t ks = 0;
        while (ks < As.size() && As[ks] < s_sep) ++ks;
        xp.v_sep = ks > 0 && ks <= ch.size() ? ch[ks - 1].v1 : 0.;
        xp.t_total = ch.back().t1 + t_up + t_B + (hasB ? down.dur() : 0.);
        m_exit_ref = M[run.last];
        if (helix) ++m_stats.strappo_helix;
        if (vertical) ++m_stats.strappo_vertical;
        return true;
        }
    next_attempt:;
    }
    return fb("no convergence");
}

// Screw reverse after the separation (stop.strappo_reverse_mm3, see StopParams): E per piece (<= 0) over the window from
// the separation (the first piece after the wipe) to the end of the lift (before "runout" / "travel" / "land"). Reverse per
// mm r_i: at every junction |r_i - r_(i-1)| <= 0.5 icv / v (v = the larger planned mean speed of the two pieces: Klipper's
// extruder corner limit would brake the head otherwise), r_i <= 0.9 e_acc / ACCEL (no acceleration cut), back to 0 at
// the window end. The shortest window prefix holding V is used (the reverse as early as possible), scaled down to V.
// Returns the reversed volume (< V when the window is too short).
double PelletScrewLaw::strappo_reverse_profile(const StrappoPlan &xp, double V, std::vector<double> &E) const
{
    const size_t n = xp.pieces.size(), m = std::min(n, xp.t.size());
    E.assign(n, 0.);
    size_t i0 = 0;
    while (i0 < m && std::strcmp(xp.pieces[i0].tag, "wipe") == 0) ++i0;
    size_t i1 = i0;
    while (i1 < m && std::strcmp(xp.pieces[i1].tag, "runout") != 0 && std::strcmp(xp.pieces[i1].tag, "travel") != 0 &&
           std::strcmp(xp.pieces[i1].tag, "land") != 0) ++i1;
    if (!(V > 0.) || i0 >= i1) return 0.;
    // lengths and mean planned speeds of the pieces [0, m)
    std::vector<double> L(m), v(m);
    double prev[3] = { m_epos[0], m_epos[1], m_epos[2] };
    for (size_t i = 0; i < m; ++i) {
        const double *p = xp.pieces[i].p;
        L[i] = std::sqrt((p[0] - prev[0]) * (p[0] - prev[0]) + (p[1] - prev[1]) * (p[1] - prev[1]) + (p[2] - prev[2]) * (p[2] - prev[2]));
        const double dt = xp.t[i] - (i ? xp.t[i - 1] : 0.);
        v[i] = dt > 1e-9 ? L[i] / dt : xp.pieces[i].F / 60.;
        for (int c = 0; c < 3; ++c) prev[c] = p[c];
    }
    const double accel = std::max(1., std::min(m_emit_accel, m_cfg.max_accel));
    const double cap = 0.9 * std::min(m_lp.mach.e_acc / accel, m_cfg.e_max_v / std::max(1., m_cfg.max_velocity));
    auto dr = [&](size_t i) {   // junction into piece i (i == m: after the last piece)
        const double va = i ? v[i - 1] : v[0], vb = i < m ? v[i] : v[m - 1];
        return 0.5 * m_lp.mach.icv / std::max(std::max(va, vb), 1.);
    };
    std::vector<double> up(m, 0.), dn(m, 0.), r(m, 0.);
    for (size_t i = i0; i < i1; ++i) up[i] = std::min(cap, (i > i0 ? up[i - 1] : 0.) + dr(i));
    double Vk = 0.;
    size_t k = i0 + 1;
    for (; k <= i1; ++k) {   // window [i0, k): r = 0 from piece k on
        for (size_t i = k; i-- > i0;) dn[i] = std::min(cap, (i + 1 < k ? dn[i + 1] : 0.) + dr(i + 1));
        Vk = 0.;
        for (size_t i = i0; i < k; ++i) { r[i] = std::min(up[i], dn[i]); Vk += r[i] * L[i]; }
        if (Vk >= V) break;
    }
    if (k > i1) k = i1;
    if (!(Vk > 0.)) return 0.;
    const double s = std::min(1., V / Vk);
    double err = 0., done = 0.;
    for (size_t i = i0; i < k; ++i) {   // 5 decimals, error diffusion
        const double want = s * r[i] * L[i] + err, e = sl_round(want, 5);
        err = want - e;
        E[i] = -e; done += e;
    }
    return done;
}

void PelletScrewLaw::put_strappo(Out &o, const StrappoPlan &xp, double V_rev)
{
    o.put(strfmt(";_ERS_EXIT strappo theta=%g y_sep=%.2f s_sep=%.1f v_sep=%.0f R_min=%.0f press=%.3f hop_z=%.3f lands=%d t=%.3f helix_r=%.2f helix_deg=%.0f",
                 xp.theta, xp.y_sep, xp.s_sep, xp.v_sep, std::min(xp.R_min, 9999.), xp.press, xp.z_top, xp.lands ? 1 : 0, xp.t_total,
                 xp.helix_r, xp.helix_deg));
    std::vector<double> E;
    const double V_done = V_rev > 0. ? strappo_reverse_profile(xp, V_rev, E) : 0.;
    if (V_done > 0.) {
        o.put(strfmt(";_ERS_EXIT strappo reverse %.3f mm3 (requested %g)", V_done, V_rev));
        m_pending_comp += m_lp.mach.eta * V_done;   // delivered back at the next restart, as the pause reverse
        ++m_stats.strappo_reverses; m_stats.strappo_reverse_mm3 += V_done;
        if (V_done < V_rev - 1e-4) ++m_stats.strappo_reverse_short;
    }
    for (size_t i = 0; i < xp.pieces.size(); ++i) {
        const StrappoPlan::Piece &p = xp.pieces[i];
        const double F = sl_round(p.F, 2), e = i < E.size() ? E[i] : 0.;
        std::string t = p.p[0] == m_epos[0] && p.p[1] == m_epos[1] ? std::string("G1") : strfmt("G1 X%.4f Y%.4f", p.p[0], p.p[1]);
        if (p.p[2] != m_epos[2]) t += strfmt(" Z%.4f", p.p[2]);
        if (e < 0.) t += strfmt(" E%.5f", e);
        if (F != m_emit_f) t += strfmt(" F%.2f", F);
        put_exit_move(o, p.p, F, t + " ;_ERS_EXIT " + p.tag + (e < 0. ? " reverse" : ""), e);
    }
    ++m_stats.strappo;
    if (xp.lands) { ++m_stats.strappo_landed; m_gap_skip = true; }
    else { m_exit_lifted = true; m_exit_z0 = xp.z0; m_exit_zhop = m_epos[2]; }
}

void PelletScrewLaw::emit_run(Out &o, const std::vector<ScrewLaw::Move> &M, const ScrewLaw::Run &run, size_t next_first)
{
    using namespace ScrewLaw;
    const MachineParams &mp = m_lp.mach;
    const double eta = mp.eta;
    const Move &m0 = M[run.first];
    auto loc = [&]() { return strfmt("layer %d, Z %.3f, run start X %.3f Y %.3f (stage line %zu)", run.layer, m0.p0[2], m0.p0[0],
                                     m0.p0[1], m0.line + 1); };
    // ---- input guardrails of the run
    if (run.arc) fail("arc moves (G2/G3) inside a run at " + loc() + ": disable arc fitting (enable_arc_fitting = 0)", &run);
    for (size_t i = run.first; i <= run.last; ++i)
        if (M[i].motion && M[i].rel_xyz) fail("relative XYZ (G91) inside a run at " + loc() + " is not supported", &run);
    double v = run.v_start, v_e = run.v_end;   // scaled below for a slowed short run
    const double A = run.A_start, A_e = run.A_end;
    const double Q = eta * A * v, Q_e = eta * A_e * v_e;
    for (size_t i = run.first; i <= run.last; ++i) if (M[i].type == MoveType::Extrude) m_stats.E_runs_in += M[i].e;
    if (!(v > 0. && A > 0. && v_e > 0. && A_e > 0.)) {   // cannot happen with E > 0 moves; kept verbatim
        ++m_stats.bad_runs;
        for (size_t i = run.first; i <= run.last; ++i) { put_verbatim(o, M[i]); if (M[i].type == MoveType::Extrude) m_stats.E_runs_out += M[i].e; }
        return;
    }
    if (!flow_ok(Q) || !flow_ok(Q_e)) {
        ++m_stats.over_flow; ++m_stats.rejected;
        fail(strfmt("delivered flow Q = eta A v = %.1f mm3/s (start: v %.2f mm/s, A %.4f mm2) / %.1f mm3/s (end: v %.2f, A %.4f) "
                    "above %.2f * machine.q_max = %.1f mm3/s at ", Q, v, A, Q_e, v_e, A_e, FLOW_GUARD_FACTOR, FLOW_GUARD_FACTOR * mp.q_max) +
             loc() + ": lower the speed, the line width or the layer height of that feature", &run);
    }
    // ---- path
    Path path;
    path.M = &M;
    path.S.push_back(0.);
    for (size_t i = run.first; i <= run.last; ++i)
        if (M[i].type == MoveType::Extrude) { path.P.push_back(i); path.S.push_back(path.S.back() + M[i].L); }
    const double L = path.S.back();
    // Spiral vase: a run left open across the layer changes (Run::open_start / open_end). A layer inside it is laid as it
    // is; the layer that starts it gets the restart only, the layer that ends it the END only (cut to the layer if longer).
    if (run.open_start && run.open_end) { lay_plain(o, path, L); return; }
    const bool restart = !run.open_start;
    // ---- END speed: v_end is the speed of the last mm, but the END covers the last L_end mm (~0.3 s). Where the input is
    // slower before the last mm (an overhang slowdown before a faster last line) the END laid there ran faster than the
    // input (an overhang at 20 mm/s laid at ~100 mm/s) and its taper started from a screw flow the screw did not have. The
    // END is designed at the highest speed v whose stretch (the last L_end(v) mm) is nowhere slower than v. L_end grows
    // with v, so the lowest input speed of the stretch only falls as v rises: the speeds that fit are an interval, found
    // by bisection. The lowest speed of the v_end stretch always fits (its stretch is inside the first one), but taken
    // as is it laid a short END at an overhang speed on a full-speed last line (x6 slower than the input at its start).
    if (!run.open_end) {
        auto lowest = [&](double vv) {   // lowest input speed over the stretch covered by an END designed at vv
            double L_e = 0.;
            end_design(vv, A_e, m_lp.knobs.k_e(vv, A_e, eta, run.layer >= 2), L_e);
            double lo_v = std::numeric_limits<double>::max();
            for (size_t k = 0; k < path.P.size(); ++k)
                if (path.S[k + 1] > L - L_e + 1e-9) lo_v = std::min(lo_v, M[path.P[k]].f / 60.);
            return lo_v;
        };
        const double tol = 1. - mp.tail_speed_tol;
        const double lo0 = lowest(v_e);
        if (lo0 < v_e * tol) {
            double lo = lo0, hi = v_e;   // lo fits, hi does not
            for (int it = 0; it < 12 && hi - lo > 0.1; ++it) {
                const double mid = 0.5 * (lo + hi);
                (lowest(mid) >= mid * tol ? lo : hi) = mid;
            }
            v_e = lo;
            ++m_stats.end_speed_cuts;
        }
    }
    // ---- model state at the restart: everything emitted so far timed; the unsettled tail provisional
    time_piece();
    ModelState st = m_st;
    long long gr = m_grid;
    double t_prev_end = m_prev_run_end_t;
    const double t_r = m_t_last;
    for (const Carry &c : m_carry) {
        integrate(c.m, st, gr);
        if (c.m.run_end) t_prev_end = c.m.t1;
    }
    if (restart) ++m_stats.runs;
    const bool first = restart && !m_model_on;
    double t_stop = 0.;
    if (first) {
        const double t_gc = t_r - m_t_origin;
        t_stop = mp.first_stop_s + t_gc;
        m_stats.first_stop_s = t_stop; m_stats.first_stop_gcode_s = t_gc;
        m_st = st = ScrewLaw::state_after_stop(m_lp, Q, t_stop, mp.sim_dt);
        m_grid = (long long)std::ceil(t_r / mp.sim_dt);
        while (m_grid > 0 && double(m_grid - 1) * mp.sim_dt >= t_r) --m_grid;
        while (double(m_grid) * mp.sim_dt < t_r) ++m_grid;
        m_model_on = true;
        log_cli(strfmt("first stop %.2f s, ASSUMED: steady state at the Q of the first run (%.1f mm3/s), END taper, then "
                       "machine.first_stop_s %.2f s (START macro: heating, purge, parking) + %.2f s of G-code before the first "
                       "extrusion (from the %s)", t_stop, Q, mp.first_stop_s, t_gc,
                       m_origin_seen ? "last START_PRINT / *PURGE* line" : "stage start"));
    } else if (restart) {
        t_stop = t_r - t_prev_end;
        ++m_stats.stops;
    }
    // ---- plan (a short run is first slowed down, Knobs::short_run_min_v: every speed of the run capped at m_run_v_cap)
    const double comp = restart ? m_pending_comp : 0.;
    m_run_v_cap = restart && !run.open_end ? short_run_cap(v, A, v_e, A_e, L, st, comp, run.layer >= 2) : 0.;
    if (m_run_v_cap > 0.) { v = std::min(v, m_run_v_cap); v_e = std::min(v_e, m_run_v_cap); }
    double G1 = 0., D2 = 0.;
    ScrewLaw::deficits(m_lp.model, eta * A * v, st, G1, D2);
    const RestartParams prm = ScrewLaw::restart_params(v, A, m_lp);
    const double G1c = G1 + (comp > 0. ? comp / prm.f : 0.);
    if (comp > 0.) { ++m_stats.comp_applied; m_stats.comp_mm3 += comp; m_pending_comp = 0.; }
    const bool wall = run.layer >= 2;
    const double k_e = m_lp.knobs.k_e(v_e, A_e, eta, wall);
    double L_end0 = 0.;
    const std::vector<Segment> &end_full = end_design(v_e, A_e, k_e, L_end0);
    PlannedRun pr = ScrewLaw::plan_run(v, A, run.open_end ? std::max(L, 1e9) : L, G1c, D2, m_lp, wall, &end_full);
    if (run.open_end) { pr.end.clear(); pr.L_end = 0.; }   // the END comes where the run ends, in a later chunk
    if (!restart) {                                       // END only: the restart was laid where the run started
        pr.restart.clear(); pr.L_fast = 0.; pr.plan = RunPlan::Full;
        pr.end = end_full; pr.L_end = L_end0;
        if (pr.L_end > L) { pr.end = ScrewLaw::truncate(end_full, L, mp.l_stand); pr.L_end = seg_length(pr.end); pr.plan = RunPlan::FastEndTrunc; }
    }
    // tail cut: first input move whose speed differs from v
    double s_cut = -1.;
    for (size_t k = 0; k < path.P.size(); ++k) {
        const double fk = m_run_v_cap > 0. ? std::min(M[path.P[k]].f / 60., m_run_v_cap) : M[path.P[k]].f / 60.;
        if (std::abs(fk - v) > mp.tail_speed_tol * v) { s_cut = path.S[k]; break; }
    }
    double tail_max = -1.;
    if (pr.plan == RunPlan::Full && restart) {
        double tmax = L - pr.L_end;
        if (s_cut >= 0. && s_cut < tmax) {
            tmax = s_cut;
            ++m_stats.tail_speed_cuts;
            pr.restart = ScrewLaw::design_restart(v, A, G1c, D2, m_lp, true, tmax, &prm);
        }
        for (int it = 0; it < 64; ++it) {
            const double over = seg_length(pr.restart) + pr.L_end - L;
            if (over <= 1e-9) break;
            tmax -= over;
            ++m_stats.tail_fits;
            pr.restart = ScrewLaw::design_restart(v, A, G1c, D2, m_lp, true, tmax, &prm);
        }
        // Fallback (only when the loop above did not converge, e.g. 120 mm/s: the restart length is a step function of
        // tail_max, 12 mm per tail segment, and the step-down after the cut overshoots by a few um): cut one tail segment
        // (v * 0.1 s) at a time until it fits. Never reached when the loop converges (C3/C4 outputs unchanged).
        for (int it = 0; !run.open_end && it < 4096 && seg_length(pr.restart) + pr.L_end > L + 1e-6; ++it) {
            tmax -= v * 0.1;
            ++m_stats.tail_fit_fallbacks;
            pr.restart = ScrewLaw::design_restart(v, A, G1c, D2, m_lp, true, tmax, &prm);
        }
        if (seg_length(pr.restart) > L + 1e-6 && run.open_end) {
            // an open run shorter in this chunk than its restart (a short run before a layer change without a stop, a short
            // first spiral layer): the restart is cut at the chunk end, as policy B cuts it on a short run, and the run goes
            // on with the input E/mm in the next chunk (no tail-segment fallback above: the cut replaces it)
            pr.restart = ScrewLaw::truncate(pr.restart, L, mp.l_stand);
            pr.L_fast = seg_length(pr.restart);
            pr.plan = RunPlan::FastTrunc;
            tmax = L;
        } else if (seg_length(pr.restart) + pr.L_end > L + 1e-6)
            fail(strfmt("internal: the restart (%.4f mm) + END (%.4f mm) do not fit the run (%.4f mm) at ", seg_length(pr.restart),
                        pr.L_end, L) + loc(), &run);
        tail_max = tmax;
    }
    if (restart) switch (pr.plan) {
    case RunPlan::Full:         ++m_stats.full; break;
    case RunPlan::FastEndTrunc: ++m_stats.fast_end_trunc; break;
    case RunPlan::FastTrunc:    ++m_stats.fast_trunc; break;
    }
    {
        std::vector<std::string> bad = ScrewLaw::check(pr.restart, v, m_lp);
        if (!bad.empty()) {
            ++m_stats.rejected;
            fail(strfmt("the restart design (v %.2f mm/s, A %.4f mm2, G1 %.2f, D2 %.2f) violates the machine constraints at ", v, A, G1c, D2) +
                 loc() + ": " + bad.front() + (bad.size() > 1 ? strfmt(" (+%zu more)", bad.size() - 1) : std::string()), &run);
        }
        bad = ScrewLaw::check(pr.end, v_e, m_lp);
        if (!bad.empty()) {
            ++m_stats.rejected;
            fail(strfmt("the END design (v %.2f mm/s, A %.4f mm2) violates the machine constraints at ", v_e, A_e) + loc() + ": " +
                 bad.front(), &run);
        }
    }
    const std::vector<Segment> R  = ScrewLaw::merge_standing(pr.restart, mp.l_stand);
    const std::vector<Segment> En = ScrewLaw::merge_standing(pr.end, mp.l_stand);
    double L_R_mov = 0., L_E_mov = 0.;
    for (const Segment &q : R)  if (q.L >= mp.l_stand) L_R_mov += q.L;
    for (const Segment &q : En) if (q.L >= mp.l_stand) L_E_mov += q.L;
    const double s_E = L - L_E_mov;   // nominal start of the END
    path.cuts[0] = path.snap(L_R_mov);
    path.cuts[1] = path.snap(s_E);
    // ---- restart header + block
    if (restart) {
        std::string s = strfmt(";_ERS_LAW restart v=%.17g A=%.17g t_stop=%.4f G1=%.17g D2=%.17g V=%.6f V2=%.6f comp=%.17g G1c=%.17g "
                               "f=%.17g L_run=%.17g plan=%s L_fast=%.17g L_end=%.17g tail_max=%.17g tail_cut=%.17g v_end=%.17g "
                               "A_end=%.17g k_e=%.17g wall=%d layer=%d z=%.4f x=%.4f y=%.4f",
                               v, A, t_stop, G1, D2, st.V, st.V2, comp, G1c, prm.f, L, run_plan_name(pr.plan), pr.L_fast, pr.L_end,
                               tail_max, s_cut, v_e, A_e, k_e, wall ? 1 : 0, run.layer, m0.p0[2], m0.p0[0], m0.p0[1]);
        if (first) s += " first_stop=assumed";
        if (run.open_end) s += " open_end=1";
        if (m_lp.coef.general) {   // law_general: the anchor laid and its bound, the creep cross-section, the fit_total step-down
            const RestartInfo &ri = pr.rinfo;
            s += strfmt(" x_s=%.17g x_s_by=%s e_c=%.17g fit=%d", ri.x_s, ri.x_s_by, ri.e_c, ri.fit ? 1 : 0);
            const std::string by = ri.x_s_by;
            ++(by == "cap_A" ? m_stats.xs_cap_A : by == "fG1" ? m_stats.xs_fG1 : by == "eonly" ? m_stats.xs_eonly :
              by == "knob" ? m_stats.xs_knob : m_stats.xs_formula);
            if (ri.fit) ++m_stats.fits;
            else if (ri.e_c < std::max(A, mp.q_max / (eta * std::min(prm.v_c, v))) - 1e-12) ++m_stats.creep_capped;
        }
        if (m_dump) log_line(s.substr(1));
        o.put(s);
    }
    if (restart) {
        ++m_stats.law_restarts;
        lay_block(o, path, R, A, true, 0., std::max(0., (En.empty() ? L : s_E) - mp.l_stand));
    }
    if (m_emit_accel != path.cur().accel_raw) put_accel(o, path.cur().accel_raw);
    // ---- middle (input E/mm) and END
    const bool has_end = !En.empty();
    // the cut between the input E/mm part and the END on a vertex when the vertex bound needs it (2026-11-08: a 0.1 mm first taper
    // piece next to a vertex braked the head from ~195 to ~75 mm/s at the start of the slowdown); the END keeps its nominal
    // boundaries (s_E), only its first piece starts at the cut
    double s_endcut = has_end ? path.snap(s_E) : L, s_nom_E = s_E;
    std::vector<Segment> En_l = En;
    if (has_end) {
        size_t j0 = En_l.size();   // the first moving END segment
        for (size_t j = 0; j < En_l.size(); ++j) if (En_l[j].L >= mp.l_stand && En_l[j].dt > 0.) { j0 = j; break; }
        if (j0 < En_l.size()) {
            Segment &q0 = En_l[j0];
            const double v0 = q0.L / q0.dt;
            const double c = vertex_cut(path, s_E, v0, path.s, s_E + q0.L - mp.l_stand);
            if (c < s_E) {
                // back: the stretch [c, s_E] joins the first END segment with the input E/mm at its speed (a plain stretch of the
                // first piece cut its E/mm by up to ~60 %, extruder ICV; a 0.2 mm split piece after a vertex braked the head to
                // ~130 mm/s, a 0.001 mm one to ~8 mm/s)
                auto it = std::upper_bound(path.S.begin(), path.S.end(), c);
                const size_t k = std::min(path.P.size() - 1, size_t(std::max<std::ptrdiff_t>(0, (it - path.S.begin()) - 1)));
                const Move &mv = (*path.M)[path.P[k]];
                const double d = s_E - c, e_in = mv.L > 0. ? mv.e / mv.L : q0.E / q0.L;
                q0.L += d; q0.E += d * e_in; q0.dt += d / v0;
                s_nom_E = c;
            }
            if (c != s_E) { s_endcut = c; ++m_stats.vertex_snaps; }
        }
    }
    lay_plain(o, path, s_endcut);
    if (has_end) {
        std::string s = strfmt(";_ERS_LAW end v=%.17g A=%.17g k_e=%.17g wall=%d plan=%s L_avail=%.17g L_end=%.17g layer=%d",
                               v_e, A_e, k_e, wall ? 1 : 0, run_plan_name(pr.plan), L - pr.L_fast, pr.L_end, run.layer);
        if (run.open_start) s += " open_start=1";
        if (m_lp.coef.general) {   // law_general: the coast floor used and why the (full) END coast stopped
            const char *why = ScrewLaw::end_stop_reason(end_full, v_e, m_lp);
            s += strfmt(" v_floor=%.17g coast_stop=%s", ScrewLaw::v_floor_eff(v_e, m_lp), why);
            const std::string w = why;
            ++(w == "T_cmax" ? m_stats.end_T_cmax : w == "floor_rel" ? m_stats.end_floor_rel : m_stats.end_floor_abs);
            if (m_lp.coef.end_coarse_v > 0. && v_e < m_lp.coef.end_coarse_v) ++m_stats.end_coarse;
        }
        if (m_dump) log_line(s.substr(1));
        o.put(s);
        ++m_stats.law_ends; ++m_stats.ends;
        lay_block(o, path, En_l, A_e, false, s_nom_E);
    }
    lay_plain(o, path, L);   // nothing left normally (rounding)
    if (!run.open_end && !m_piece.empty()) m_piece.back().run_end = true;
    // ---- pause (+ screw reverse on layers >= 2) (+ strappo press at its end); stop of the run's object (object_overrides)
    const StopParams stop_base = m_lp.stop;
    if (M[run.last].obj >= 0 && !m_lp.stop_by_object.empty()) {
        const std::string &name = m_objects[size_t(M[run.last].obj)];
        for (const auto &so : m_lp.stop_by_object)
            if (name.find(so.first) != std::string::npos) { m_lp.stop = so.second; break; }
    }
    StrappoPlan xp;
    const bool strappo = has_end && m_lp.stop.strappo_deg > 0. && plan_strappo(o, M, run, next_first, xp);
    if (has_end) {
        double rest = mp.pause_s;
        const Move &ml = M[run.last];
        if (m_lp.stop.reverse_mm3 > 0. && run.layer >= 2) {
            const double V = m_lp.stop.reverse_mm3, T = m_lp.stop.reverse_time_s, a = mp.e_acc;
            const double aT = a * T, disc = aT * aT - 4. * a * V;
            double vr = disc >= 0. ? (aT - std::sqrt(disc)) / 2. : std::sqrt(a * V);   // trapezoid lasting T, else triangle
            vr = std::min(vr, m_cfg.e_max_v);
            const double F = sl_round(vr * 60., 2), vv = F / 60.;
            const double Tr = vv * vv / a <= V ? V / vv + vv / a : 2. * std::sqrt(V / a);
            Move mv;
            mv.role = ml.role; mv.layer = ml.layer; mv.scv = ml.scv;
            mv.accel_raw = m_emit_accel; mv.accel = std::min(m_emit_accel, m_cfg.max_accel);
            for (int c = 0; c < 3; ++c) mv.p0[c] = mv.p1[c] = m_epos[c];
            mv.type = MoveType::Retract; mv.motion = mv.has_f = true;
            mv.e = -sl_round(V, 5); mv.f = F;
            kinematics(mv, 0., 0., 0., 0., false);
            mv.line = m_out_line + o.lines;
            o.put(strfmt("G1 E%.5f F%.2f ;_ERS_REV screw reverse %g mm3 in %.3f s", mv.e, F, V, Tr));
            m_emit_f = F;
            push_move(std::move(mv), "screw reverse");
            m_pending_comp += eta * V;
            ++m_stats.reverses;
            rest = mp.pause_s - Tr;
            if (rest < 0.0005) {
                ++m_stats.pause_extended;
                SL_LOG_WARN("[SCREWLAW] the screw reverse (" << Tr << " s) does not fit machine.pause_s " << mp.pause_s
                            << " s: the pause is extended to the reverse (" << loc() << ")");
            }
        }
        const double t_press = strappo && xp.press > 0. ? std::clamp(0.8 * rest, 0.05, 0.25) : 0.;
        if (t_press > 0.) rest = std::max(0., rest - t_press);
        const int P = int(std::lround(rest * 1000.));
        if (P >= 1) {
            Move mv;
            mv.role = ml.role; mv.layer = ml.layer;
            for (int c = 0; c < 3; ++c) mv.p0[c] = mv.p1[c] = m_epos[c];
            mv.type = MoveType::Dwell; mv.plan = true; mv.dwell = P / 1000.;
            mv.line = m_out_line + o.lines;
            o.put(strfmt("G4 P%d ;_ERS_PAUSE", P));
            push_move(std::move(mv), "pause");
            ++m_stats.pauses;
        }
        if (t_press > 0.) {   // the face pressed into the bead at the end of the pause (slow: no Z velocity step)
            m_exit_ref = ml;
            const double p1[3] = { m_epos[0], m_epos[1], sl_round(m_epos[2] - xp.press, 4) };
            const double F = sl_round(xp.press / t_press * 60., 2);
            put_exit_move(o, p1, F, strfmt("G1 Z%.4f F%.2f ;_ERS_EXIT press %.3f mm", p1[2], F, xp.press));
        }
    }
    if (strappo) put_strappo(o, xp, run.layer >= 2 ? m_lp.stop.strappo_reverse_mm3 : 0.);
    else if (m_lp.stop.exit_mm > 0. && has_end) put_exit(o, M, run);   // fast_trunc (no END, no pause): no exit either
    if (m_emit_accel != M[run.last].accel_raw) put_accel(o, M[run.last].accel_raw);
    m_lp.stop = stop_base;
    m_run_v_cap = 0.;
}

// Stop exit (StopParams): lift exit_hop_mm, then exit_mm forward along the direction of the last moving extrusion of
// the run (shortened to stay inside the printable area), at the current ACCEL. The head then STAYS lifted over the
// input moves of the gap (m_exit_lifted, see put_verbatim): the slicer travel normally lifts / lands by itself
// (needs_lift is forced with the law) and from its first Z move on its Z is the real one; if the next run comes first
// (a short flat travel or a dwell only), exit_down() lands at the layer Z right before it. Landing at once instead let a
// short flat input travel after the run end (Orca wipe_on_loops: ~0.2 x nozzle inwards) bring the head back over the
// part at the layer Z (stool slab 2026-10-30). Timed like every emitted move (the stop time of the next restart includes it).
void PelletScrewLaw::put_exit_move(Out &o, const double p1[3], const std::string &txt)
{
    put_exit_move(o, p1, sl_round(m_lp.stop.exit_speed_mm_s * 60., 2), txt);
}

void PelletScrewLaw::put_exit_move(Out &o, const double p1[3], double F, const std::string &txt, double e)
{
    using namespace ScrewLaw;
    Move mv;
    mv.role = m_exit_ref.role; mv.layer = m_exit_ref.layer; mv.scv = m_exit_ref.scv;
    mv.accel_raw = m_emit_accel; mv.accel = std::min(m_emit_accel, m_cfg.max_accel);
    for (int c = 0; c < 3; ++c) { mv.p0[c] = m_epos[c]; mv.p1[c] = p1[c]; }
    mv.type = e < 0. ? MoveType::Retract : p1[2] != m_epos[2] ? MoveType::ZMove : MoveType::Travel;
    mv.motion = mv.has_f = true; mv.f = F; mv.e = e;
    const double ddx = mv.p1[0] - mv.p0[0], ddy = mv.p1[1] - mv.p0[1], ddz = mv.p1[2] - mv.p0[2];
    kinematics(mv, ddx, ddy, ddz, std::sqrt(ddx * ddx + ddy * ddy), false);
    mv.line = m_out_line + o.lines;
    o.put(txt);
    m_emit_f = F;
    for (int c = 0; c < 3; ++c) m_epos[c] = mv.p1[c];
    push_move(std::move(mv), e < 0. ? "strappo reverse" : "stop exit");
    ++m_stats.law_lines;
}

void PelletScrewLaw::exit_down(Out &o)
{
    if (!m_exit_lifted) return;
    m_exit_lifted = false;
    const double p1[3] = { m_epos[0], m_epos[1], m_exit_z0 };
    put_exit_move(o, p1, strfmt("G1 Z%.3f F%.2f ;_ERS_EXIT down", m_exit_z0, sl_round(m_lp.stop.exit_speed_mm_s * 60., 2)));
    ++m_stats.exit_downs;
}

void PelletScrewLaw::put_exit(Out &o, const std::vector<ScrewLaw::Move> &M, const ScrewLaw::Run &run)
{
    using namespace ScrewLaw;
    const StopParams &sp = m_lp.stop;
    double dx = 0., dy = 0.;
    for (size_t i = run.last + 1; i-- > run.first;) {
        const Move &m = M[i];
        if (m.type != MoveType::Extrude) continue;
        const double ex = m.p1[0] - m.p0[0], ey = m.p1[1] - m.p0[1], l = std::sqrt(ex * ex + ey * ey);
        if (l > 1e-6) { dx = ex / l; dy = ey / l; break; }
    }
    double len = (dx == 0. && dy == 0.) ? 0. : sp.exit_mm;
    for (int c = 0; c < 2; ++c) {   // keep the end point inside the printable area
        const double d = c == 0 ? dx : dy, p = m_epos[c];
        if (d > 1e-12) len = std::min(len, (m_cfg.bed_max[c] - p) / d);
        if (d < -1e-12) len = std::min(len, (m_cfg.bed_min[c] - p) / d);
    }
    const double z0 = m_epos[2], F = sl_round(sp.exit_speed_mm_s * 60., 2);
    m_exit_ref = M[run.last];
    const bool hop = sp.exit_hop_mm > 0.;
    if (hop) {
        const double p1[3] = { m_epos[0], m_epos[1], sl_round(z0 + sp.exit_hop_mm, 3) };
        put_exit_move(o, p1, strfmt("G1 Z%.3f F%.2f ;_ERS_EXIT hop", p1[2], F));
    }
    if (len >= 0.5) {
        const double p1[3] = { sl_round(m_epos[0] + dx * len, 4), sl_round(m_epos[1] + dy * len, 4), m_epos[2] };
        put_exit_move(o, p1, strfmt("G1 X%.4f Y%.4f F%.2f ;_ERS_EXIT forward %.2f mm", p1[0], p1[1], F, len));
    }
    if (hop) {
        m_exit_lifted = true;
        m_exit_z0 = z0;
        m_exit_zhop = m_epos[2];
    }
    ++m_stats.exits;
}

std::string PelletScrewLaw::emit_chunk(const std::string &g)
{
    using namespace ScrewLaw;
    const auto t_beg = std::chrono::steady_clock::now();
    double pos0[3] = { m_pos[0], m_pos[1], m_pos[2] };
    parse(g);
    if (m_stats.absolute_e)
        fail("absolute E distances (M82) are not supported: enable use_relative_e_distances (M83) in the printer profile", nullptr);
    input_guardrails();
    find_runs();
    gap_guardrails();
    std::vector<Move> M;
    M.swap(m_moves);
    Out o;
    o.g = &g;
    o.s.reserve(g.size() + g.size() / 4 + 4096);
    if (!M.empty() && M.front().eol == 2) o.eol = "\r\n";
    for (int c = 0; c < 3; ++c) m_epos[c] = pos0[c];
    if (m_exit_lifted) m_epos[2] = m_exit_zhop;   // exit of the previous chunk not landed yet
    size_t cur = 0;
    for (size_t r = 0; r < m_runs.size(); ++r) {
        const Run &run = m_runs[r];
        for (; cur < run.first; ++cur) put_verbatim(o, M[cur], long(cur) == m_origin_idx);
        m_gap_skip = false;
        exit_down(o);   // still lifted from the previous stop exit: land at the layer Z on the restart point
        emit_run(o, M, run, r + 1 < m_runs.size() ? m_runs[r + 1].first : size_t(-1));
        cur = run.last + 1;
    }
    m_gap_skip = false;   // (the last run of the chunk has no landing)
    for (; cur < M.size(); ++cur) put_verbatim(o, M[cur], long(cur) == m_origin_idx);
    time_piece();
    m_out_line += o.lines;
    m_line_base += M.size();
    m_origin_idx = -1;
    m_stats.law_time += std::chrono::duration<double>(std::chrono::steady_clock::now() - t_beg).count();
    return std::move(o.s);
}

void PelletScrewLaw::finish()
{
    // end of the print: the carried tail is final with the stop at the end
    for (const Carry &c : m_carry) {
        if (m_timing_sink) m_timing_sink(c.gline, c.m.type, c.m.t0, c.m.t1);
        integrate(c.m, m_st, m_grid);
    }
    m_carry.clear();
}

void PelletScrewLaw::begin_object()
{
    m_layer = 0;
    m_layer_z = -1e9;
}

std::string PelletScrewLaw::process_layer(std::string &&gcode, bool run_continues, bool more_layers)
{
    if (!m_lp.mach.stop_travel_counts_z)
        return process_chunk(std::move(gcode), run_continues);
    // The chunk processed now ends at the first extrusion of this layer: it holds the last run of the previous layer and
    // the whole gap after it (layer change, travel), so find_runs decides on the real gap. The text from that extrusion on
    // is the start of the next chunk; the first line held always extrudes, so the run is left open (run_continues) unless
    // the gap had a stop.
    if (!more_layers) {
        std::string all = std::move(m_hold);
        m_hold.clear();
        all += gcode;
        return process_chunk(std::move(all), run_continues);
    }
    const size_t cut = sl_first_extrusion(gcode);
    if (cut == std::string::npos) {   // no extrusion in this layer: the gap goes on, decided with a later layer
        m_hold += gcode;
        return std::string();
    }
    std::string part = std::move(m_hold);
    part.append(gcode, 0, cut);
    m_hold.assign(gcode, cut, std::string::npos);
    if (part.empty()) return part;
    return process_chunk(std::move(part), true);
}

std::string PelletScrewLaw::process_chunk(std::string &&gcode, bool run_continues)
{
    ++m_stats.chunks;
    m_run_continues = run_continues;
    if (gcode.empty()) return std::move(gcode);
    if (m_mode == ScrewLaw::StageMode::Emit) return emit_chunk(gcode);
    if (m_passthrough) { m_line_base += size_t(std::count(gcode.begin(), gcode.end(), '\n')) + (gcode.back() != '\n'); return std::move(gcode); }
    parse(gcode);
    input_guardrails();   // warning only (Dry / Annotate)
    std::vector<std::pair<size_t, std::string>> notes;
    if (!m_passthrough) {   // (an M82 in this chunk: nothing of the chunk is analysed)
        move_time();
        if (m_origin_idx >= 0) { m_t_origin = m_moves[size_t(m_origin_idx)].t0; m_origin_seen = true; m_origin_idx = -1; }
        find_runs();
        gap_guardrails();   // warning only (Dry / Annotate)
        analyse(m_mode == ScrewLaw::StageMode::Annotate ? &notes : nullptr);
    }
    m_line_base += m_moves.size();

    // Dry / Annotate: rebuild the chunk from the line slices (+ the notes)
    std::string out;
    out.reserve(gcode.size() + notes.size() * 160);
    size_t ni = 0;
    auto eol_of = [](const ScrewLaw::Move &m) { return m.eol == 2 ? "\r\n" : "\n"; };
    for (size_t i = 0; i < m_moves.size(); ++i) {
        const ScrewLaw::Move &m = m_moves[i];
        for (; ni < notes.size() && notes[ni].first == i; ++ni) { out += notes[ni].second; out += eol_of(m); }
        out.append(gcode, m.begin, m.len + m.eol);
    }
    if (ni < notes.size()) {
        const ScrewLaw::Move *last = m_moves.empty() ? nullptr : &m_moves.back();
        if (last != nullptr && last->eol == 0) out += "\n";
        for (; ni < notes.size(); ++ni) { out += notes[ni].second; out += last != nullptr ? eol_of(*last) : "\n"; }
    }
    if (m_mode == ScrewLaw::StageMode::Dry && out != gcode) {
        SL_LOG_ERROR("[SCREWLAW] DRY: the rebuilt chunk " << m_stats.chunks << " differs from the input (parser bug): the input is returned");
        return std::move(gcode);
    }
    return out;
}

void PelletScrewLaw::log_stats() const
{
    const Stats &s = m_stats;
    std::ostringstream os;
    os << "[SCREWLAW] mode " << ScrewLaw::stage_mode_name(m_mode) << (s.absolute_e ? " (ABSOLUTE E: pass-through)" : "")
       << " | parser: chunks=" << s.chunks << " layers=" << s.layers << " lines=" << s.lines << " comments=" << s.comments
       << " empty=" << s.empty << " macros=" << s.macros << " known=" << s.known << " unknown=" << s.unknown
       << " unsupported=" << s.unsupported << " no_motion_g1=" << s.no_motion_g1 << " moves:";
    for (int k = 0; k < 8; ++k) os << " " << ScrewLaw::move_type_name(ScrewLaw::MoveType(k)) << "=" << s.moves[k];
    os << " | time " << strfmt("%.1f", s.t_total) << " s"
       << " | runs: restarts=" << s.runs << " ends=" << s.ends << " stops=" << s.stops << " (travel " << s.stop_travel
       << ", z " << s.stop_z << ", dwell " << s.stop_dwell << ", retract " << s.stop_retract << ") chunk_splits=" << s.chunk_splits << " chunk_joins=" << s.chunk_joins
       << " | plans" << (m_mode == ScrewLaw::StageMode::Emit ? "" : " (not emitted)") << ": full=" << s.full
       << " fast_end_trunc=" << s.fast_end_trunc << " fast_trunc=" << s.fast_trunc
       << " bad=" << s.bad_runs << " | guardrails" << (m_mode == ScrewLaw::StageMode::Emit ? "" : " (report only)")
       << ": unsupported_runs=" << s.unsupported_runs << " over_flow=" << s.over_flow
       << " input retracts/fw/wipes=" << s.in_retracts << "/" << s.in_fw_retracts << "/" << s.in_wipes
       << " | first stop " << (s.first_stop_s >= 0 ? strfmt("%.2f s assumed (first_stop_s %.2f + %.2f s of G-code)", s.first_stop_s,
                                                            m_lp.mach.first_stop_s, s.first_stop_gcode_s)
                                                   : std::string("n/a"))
       << " | lookahead: carried moves " << s.carried << ", provisional restarts " << s.provisional
       << " | pre-first-run E moves " << s.pre_first_e << ", model steps " << s.model_steps << ", END cache " << s.end_cache_hits
       << "/" << (s.end_cache_hits + s.end_cache_misses);
    if (m_mode == ScrewLaw::StageMode::Emit)
        os << " | EMIT: restarts=" << s.law_restarts << " ends=" << s.law_ends << " law lines=" << s.law_lines << " (standing "
           << s.standing_lines << ") split=" << s.split_lines << " verbatim run moves=" << s.verbatim_run_moves << " ACCEL lines="
           << s.accel_lines << " F restores=" << s.f_restores << " pauses=" << s.pauses << " exits=" << s.exits << " (downs " << s.exit_downs << ", lifted input moves " << s.exit_lifted_moves << ") user pauses=" << s.user_pauses << " reverses=" << s.reverses
           << " (pause extended " << s.pause_extended << ") compensated restarts=" << s.comp_applied
           << strfmt(" (%.1f mm3)", s.comp_mm3) << " tail speed cuts=" << s.tail_speed_cuts << " tail fits=" << s.tail_fits << " (fallbacks " << s.tail_fit_fallbacks << ")"
           << " END speed cuts=" << s.end_speed_cuts
           << " tiny pieces skipped=" << s.tiny_skipped << " fine-XY lines=" << s.fine_xy << " vertex snaps=" << s.vertex_snaps
           << " strappo exits=" << s.strappo << " (helix " << s.strappo_helix << ", vertical " << s.strappo_vertical << ", landed " << s.strappo_landed
           << ", reverse " << s.strappo_reverses << strfmt(" %.1f mm3", s.strappo_reverse_mm3) << " short " << s.strappo_reverse_short
           << ", gap lines replaced " << s.gap_skipped << ", fallbacks" << [&] { std::string f; for (const auto &kv : s.strappo_fallback) f += " " + kv.first + ":" + std::to_string(kv.second); return f.empty() ? std::string(" none") : f; }() << ")"
           << strfmt(" | run E in %.1f out %.1f mm3 (%+.1f) | emitter %.2f s", s.E_runs_in, s.E_runs_out, s.E_runs_out - s.E_runs_in,
                     s.law_time);
    if (m_mode == ScrewLaw::StageMode::Emit && m_lp.coef.general)
        os << " | law_general: anchor by formula/knob/cap_A/fG1/eonly " << s.xs_formula << "/" << s.xs_knob << "/" << s.xs_cap_A << "/"
           << s.xs_fG1 << "/" << s.xs_eonly << ", fit_total " << s.fits << ", creep capped " << s.creep_capped << " | END coast stop floor_abs/floor_rel/T_cmax "
           << s.end_floor_abs << "/" << s.end_floor_rel << "/" << s.end_T_cmax << ", coarse " << s.end_coarse;
    SL_LOG_INFO(os.str());
#ifndef SCREWLAW_STANDALONE
    // the CLI shows only stderr: the summary there too
    fprintf(stderr, "[SCREWLAW] mode %s: restarts %zu (full %zu, fast_end_trunc %zu, fast_trunc %zu; short runs slowed %zu, "
                    "%zu at the minimum speed), ends %zu, reverses %zu, "
                    "compensated %zu, first stop %.2f s ASSUMED (first_stop_s %.2f + %.2f s of G-code), time %.1f s, chunks %zu\n",
            ScrewLaw::stage_mode_name(m_mode), m_mode == ScrewLaw::StageMode::Emit ? s.law_restarts : s.runs, s.full,
            s.fast_end_trunc, s.fast_trunc, s.short_slowed, s.short_at_min,
            m_mode == ScrewLaw::StageMode::Emit ? s.law_ends : s.ends, s.reverses, s.comp_applied,
            s.first_stop_s, m_lp.mach.first_stop_s, s.first_stop_gcode_s, s.t_total, s.chunks);
    fprintf(stderr, "%s\n", os.str().c_str());
    fflush(stderr);
#endif
}

} // namespace Slic3r
