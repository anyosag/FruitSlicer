// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
// fruitslicer — resin support generator CLI.

#include <CLI/CLI.hpp>
// On Windows CLI11 brings in <windows.h>, whose "near" and "far" macros (left
// over from 16-bit Windows) would wipe out the fields called near in
// stability/Stability.h.
#ifdef near
#undef near
#endif
#ifdef far
#undef far
#endif
#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <fstream>
#include <iostream>

#include "calibration/ABPlate.h"
#include "calibration/CalibrationFit.h"
#include "calibration/CalibrationPlates.h"
#include "calibration/Coupons.h"
#include "formats/GooCompare.h"
#include "formats/GooExport.h"
#include "formats/GooFile.h"
#include "formats/GooSetup.h"
#include "io/PngWriter.h"
#include "io/Render.h"
#include "layers/IslandGraph.h"
#include "layers/LayerStack.h"
#include "mesh/MeshAnalysis.h"
#include "mesh/ModelLoad.h"
#include "mesh/Placement.h"
#include "mesh/ObjIO.h"
#include "mesh/StlIO.h"
#include "printer/PrinterProfile.h"
#include "stability/Stability.h"
#include "stability/StabilityReport.h"
#include "support/PointGenerator.h"
#include "support/OrientationSearch.h"
#include "support/SupportIO.h"
#include "support/SupportSettings.h"
#include "support/SupportTree.h"
#include "support/SupportValidator.h"

using namespace fruit;
using json = nlohmann::json;

namespace {

struct PlacementOpts {
    std::vector<double> rotate{0, 0, 0};
    double elevate = 5.0;
    double scale = 1.0;
};

void addPlacement(CLI::App* cmd, PlacementOpts& o) {
    cmd->add_option("--rotate", o.rotate, "Rotation in degrees about X, Y, Z (applied in that order)")
        ->expected(3);
    cmd->add_option("--elevate", o.elevate, "Height of the model's lowest point above the plate (mm)");
    cmd->add_option("--scale", o.scale, "Uniform scale applied before rotation (e.g. 1000 for metres)");
}

Placement toPlacement(const PlacementOpts& o) {
    Placement p;
    p.scale = o.scale;
    p.rotation_deg = {o.rotate[0], o.rotate[1], o.rotate[2]};
    p.elevation = o.elevate;
    return p;
}

// What loading did to make the mesh watertight. The repair measures in the
// file's own units; `scale` is the one the model is placed at, so that the
// sizes are those of the print.
json repairJson(const RepairReport& r, double scale = 1.0) {
    return {{"open_edges_in_file", r.open_edges_before}, {"open_edges_left", r.open_edges_after},
            {"faces_turned", r.faces_flipped},           {"faces_removed", r.faces_removed},
            {"gaps_closed", r.gaps_closed},               {"widest_gap_mm", r.widest_gap * scale},
            {"holes_filled", r.holes_filled},             {"largest_hole_mm", r.largest_hole * scale},
            {"patch_faces", r.patch_faces},               {"patch_area_mm2", r.patch_area * scale * scale}};
}

// One line for the terminal when a file needed repair, or could not be.
void sayRepair(const std::string& path, const RepairReport& r) {
    if (r.open_edges_before == 0) return;
    if (!r.watertight()) {
        std::cerr << path << ": " << r.open_edges_after << " open edges, not repaired; layers may be wrong\n";
        return;
    }
    std::cerr << path << ": repaired (" << r.open_edges_before << " open edges): " << r.holes_filled << " holes filled, "
              << r.gaps_closed << " gaps closed, " << r.faces_flipped << " faces turned, " << r.faces_removed
              << " faces removed\n";
}

TriangleMesh loadPlaced(const std::string& path, const PlacementOpts& o, json* report = nullptr) {
    const LoadedModel m = loadModel(path);
    if (m.mesh.faceCount() == 0) throw std::runtime_error(path + " has no faces: there is nothing to print");
    sayRepair(path, m.repair);
    if (report) {
        (*report)["shells_flipped"] = m.shells_flipped;
        (*report)["cavities"] = m.cavities;
        if (m.repair.open_edges_before) (*report)["repair"] = repairJson(m.repair, o.scale);
    }
    return placeModel(m.mesh, toPlacement(o));
}

json placementJson(const PlacementOpts& o, bool on_plate, double layer_h) {
    return {{"rotate", o.rotate}, {"elevate", o.elevate}, {"scale", o.scale}, {"on_plate", on_plate},
            {"layer_height", layer_h}};
}

json bboxJson(const BBox3& b) {
    return {{"min", {b.min.x, b.min.y, b.min.z}}, {"max", {b.max.x, b.max.y, b.max.z}}};
}

// The model as FruitSlicer loads it, written out: repaired, every shell
// facing outward. For another slicer, or to look at what the repair did.
int cmdRepair(const std::string& path, const std::string& out) {
    const LoadedModel m = loadModel(path);
    json r = repairJson(m.repair);
    r["file"] = path;
    r["triangles"] = m.mesh.faceCount();
    r["shells"] = m.shells;
    r["shells_flipped"] = m.shells_flipped;
    r["cavities"] = m.cavities;
    r["volume_mm3"] = m.mesh.volume();
    if (!out.empty()) {
        writeStl(out, m.mesh);
        r["written"] = out;
    }
    std::cout << r.dump(2) << "\n";
    return m.repair.watertight() ? 0 : 1;
}

int cmdInfo(const std::string& path) {
    const LoadedModel m = loadModel(path);
    const TriangleMesh& mesh = m.mesh;
    const auto minima = findMinima(mesh);
    json r;
    r["file"] = path;
    r["triangles"] = mesh.faceCount();
    r["vertices"] = mesh.vertexCount();
    r["shells"] = m.shells;
    r["shells_flipped"] = m.shells_flipped;
    r["closed_manifold"] = mesh.isClosedManifold();
    // Whether every layer has a clear inside and outside, after repair.
    r["watertight"] = m.repair.watertight();
    r["repair"] = repairJson(m.repair);
    r["bbox"] = bboxJson(mesh.bbox());
    r["volume_mm3"] = mesh.volume();
    r["surface_area_mm2"] = mesh.surfaceArea();
    r["downward_minima"] = minima.size();
    std::cout << r.dump(2) << "\n";
    return 0;
}

int cmdSlice(const std::string& path, const PlacementOpts& place, double layer_h, const std::string& png_dir,
             double png_px, int every, const std::string& json_out) {
    const PrinterProfile printer = PrinterProfile::saturn4Ultra16k();
    json r;
    TriangleMesh mesh = loadPlaced(path, place, &r);
    SliceStats stats;
    const LayerStack layers = sliceModel(mesh, layer_h, &stats);
    const IslandGraph graph(layers, printer.pixelY());  // ~1 px lateral link tolerance
    const auto islands = graph.islands();

    double max_area = 0;
    size_t max_layer = 0;
    for (size_t i = 0; i < layers.size(); ++i) {
        const double a = area(layers.slices[i]);
        if (a > max_area) { max_area = a; max_layer = i; }
    }
    const BBox3 b = mesh.bbox();
    r["file"] = path;
    r["printer"] = printer.name;
    r["layer_height"] = layer_h;
    r["layers"] = layers.size();
    r["open_chains"] = stats.open_chains;
    r["bbox"] = bboxJson(b);
    r["fits_plate"] = printer.fitsXY(b.min.x, b.min.y) && printer.fitsXY(b.max.x, b.max.y) && b.max.z <= printer.build_z;
    r["peak_layer_area_mm2"] = max_area;
    r["peak_layer"] = max_layer;
    r["parts"] = graph.parts().size();
    r["islands"] = islands.size();
    json isl = json::array();
    for (int id : islands) {
        const LayerPart& p = graph.part(id);
        isl.push_back({{"layer", p.layer}, {"z", layers.sample_z[p.layer]}, {"area_mm2", p.area},
                       {"center", {p.box.center().x, p.box.center().y}}});
    }
    r["island_list"] = isl;

    if (!png_dir.empty()) {
        std::filesystem::create_directories(png_dir);
        RasterWindow win;
        win.area.extend({b.min.x - 1, b.min.y - 1});
        win.area.extend({b.max.x + 1, b.max.y + 1});
        win.pixel = png_px;
        for (size_t i = 0; i < layers.size(); i += static_cast<size_t>(std::max(1, every))) {
            int w = 0, h = 0;
            const auto img = rasterize(layers.slices[i], win, w, h);
            char name[64];
            std::snprintf(name, sizeof name, "layer_%05zu.png", i);
            writePngGray((std::filesystem::path(png_dir) / name).string(), w, h, img);
        }
    }
    if (!json_out.empty()) std::ofstream(json_out) << r.dump(2) << "\n";
    // Keep stdout short for large models.
    json brief = r;
    brief.erase("island_list");
    std::cout << brief.dump(2) << "\n";
    return 0;
}

int cmdCoupon(const std::string& kind, const std::string& out, double layer_h, const std::string& png_dir) {
    Coupon c;
    if (kind == "overlap") c = overlapCoupon();
    else if (kind == "orientation") c = orientationCoupon();
    else if (kind == "crowns" || kind == "crowns-tall") c = crownsCoupon(kind == "crowns-tall");
    else {
        std::cerr << "unknown coupon '" << kind << "' (available: overlap, orientation, crowns, crowns-tall)\n";
        return 2;
    }
    const std::string stl = out.empty() ? kind + "_coupon.stl" : out;
    writeStl(stl, c.mesh);
    json r;
    r["coupon"] = c.name;
    r["stl"] = stl;
    r["triangles"] = c.mesh.faceCount();
    json checks = json::array();
    for (const auto& k : c.checks) checks.push_back({{"z_mm", k.z}, {"expect", k.expect}});
    r["checks"] = checks;
    if (!png_dir.empty()) {
        // Reference slices from FruitSlicer's own (union) slicer, to compare
        // against the third-party slicer preview.
        std::filesystem::create_directories(png_dir);
        // The coupon's own footprint plus a 1 mm margin (the orientation
        // coupon's F sits off-centre on purpose).
        const BBox3 cb = c.mesh.bbox();
        RasterWindow win;
        win.area.extend({cb.min.x - 1, cb.min.y - 1});
        win.area.extend({cb.max.x + 1, cb.max.y + 1});
        win.pixel = 0.05;
        for (const auto& k : c.checks) {
            const double z = (std::floor(k.z / layer_h) + 0.5) * layer_h;
            int w = 0, h = 0;
            const auto img = rasterize(sliceMeshAt(c.mesh, z), win, w, h);
            char name[64];
            std::snprintf(name, sizeof name, "%s_z%05.2f.png", kind.c_str(), k.z);
            writePngGray((std::filesystem::path(png_dir) / name).string(), w, h, img);
        }
    }
    std::cout << r.dump(2) << "\n";
    return 0;
}

int cmdCalibrate(const std::string& kind, const std::string& out, const std::string& manifest_path,
                 const std::string& csv_path, int seed, int replicates) {
    const PrinterProfile printer = PrinterProfile::saturn4Ultra16k();
    CalibrationPlate plate;
    auto apply = [&](PlateCommon& c) {
        if (seed >= 0) c.seed = static_cast<uint32_t>(seed);
        if (replicates > 0) c.replicates = replicates;
    };
    if (kind == "tips") {
        TipsPlateOptions o;
        apply(o.common);
        plate = tipsPlate(o, printer);
    } else if (kind == "spacing") {
        SpacingPlateOptions o;
        apply(o.common);
        plate = spacingPlate(o, printer);
    } else if (kind == "islands") {
        IslandsPlateOptions o;
        apply(o.common);
        plate = islandsPlate(o, printer);
    } else {
        std::cerr << "unknown plate '" << kind << "' (available: tips, spacing, islands)\n";
        return 2;
    }
    writeStl(out, plate.mesh);
    const json manifest = plate.manifest();
    const std::string mpath = manifest_path.empty() ? out + ".json" : manifest_path;
    const std::string cpath = csv_path.empty() ? out + ".results.csv" : csv_path;
    std::ofstream(mpath) << manifest.dump(2) << "\n";
    std::ofstream(cpath) << plate.csvTemplate();
    const BBox3 b = plate.mesh.bbox();
    json r{{"plate", kind},
           {"stl", out},
           {"manifest", mpath},
           {"results_csv", cpath},
           {"coupons", plate.coupons.size()},
           {"grid", {{"rows", plate.rows}, {"cols", plate.cols}, {"cell_mm", plate.cell}}},
           {"triangles", plate.mesh.faceCount()},
           {"height_mm", b.max.z}};
    std::cout << r.dump(2) << "\n";
    return 0;
}

// Settings shared by points / support / orient.
struct GenCli {
    std::string profile;
    double critical_angle = -1;  // < 0: profile or built-in default
    std::string hinge;           // side of the vat hinge: +x, -x, +y, -y
    double peel_bias = -1;       // < 0: 0.25 when a hinge is given
    bool on_plate = false;
    double tip_limit = -1;       // < 0: the planner's own (1, or 0.7 with a measured table); 0: off
};

void addGenOptions(CLI::App* cmd, GenCli& g) {
    cmd->add_option("--profile", g.profile, "Resin profile from `fruitslicer fit`");
    cmd->add_option("--critical-angle", g.critical_angle,
                    "Surfaces leaning more than this from vertical need support (deg)");
    cmd->add_option("--hinge", g.hinge,
                    "Side of the tilting vat's hinge on the plate: +x, -x, +y or -y. Facing the printer, -y is the "
                    "front and +x the left (the print hangs upside down)")
        ->check(CLI::IsMember({"+x", "-x", "+y", "-y"}));
    cmd->add_option("--peel-bias", g.peel_bias,
                    "Extra peel demand on the side far from the hinge (default 0.25 with --hinge; UNVERIFIED size)");
    cmd->add_flag("--on-plate", g.on_plate, "Print standing on the build plate: no elevation, no raft");
    cmd->add_option("--tip-limit", g.tip_limit,
                    "No tip is asked to carry more than this many times what it is trusted with, as the replay "
                    "shares each layer's pull (default 1, or 0.7 with a profile's measured tips; 0: only the "
                    "tips of a piece together)");
}

// Resin profile first, then explicit command-line overrides (cfg's layer
// height and density are set by the caller).
void applySettings(const GenCli& g, SupportConfig& cfg, TreeConfig* tc, json& r) {
    if (g.peel_bias >= 0 && g.hinge.empty()) throw std::runtime_error("--peel-bias needs --hinge");
    json profile;
    if (!g.profile.empty()) {
        std::ifstream in(g.profile);
        if (!in) throw std::runtime_error("cannot open profile " + g.profile);
        profile = json::parse(in);
        r["profile"] = g.profile;
    }
    SupportChoices c;
    c.layer_height = cfg.layer_height;
    c.density = cfg.coverage.density;
    c.critical_angle = g.critical_angle;
    if (!g.hinge.empty()) c.hinge = parseHinge(g.hinge);
    c.peel_bias = g.peel_bias;
    c.on_plate = g.on_plate;
    auto notes = resolveSettings(g.profile.empty() ? nullptr : &profile, c, cfg, tc);
    // Values typed for the resin on the app's Resins page (kept in the
    // profile under "yours", by the app's own setting names). Only the app
    // knows those settings: here they are not used, and the numbers are
    // worked out without them.
    if (profile.is_object() && profile.contains("yours") && profile["yours"].is_object() && !profile["yours"].empty()) {
        std::string names;
        for (const auto& [k, v] : profile["yours"].items()) names += (names.empty() ? "" : ", ") + k;
        notes.push_back("This resin has values of its own from the app's Resins page (" + names +
                        "). They are not used here, only in the app: these numbers are worked out without them.");
    }
    if (!notes.empty()) r["profile_notes"] = notes;
    if (g.tip_limit >= 0) cfg.tip_load_limit = g.tip_limit;
    if (c.hinge) r["peel"] = {{"hinge", g.hinge}, {"bias", cfg.peel_bias}};
    if (g.on_plate) {
        // What `goo --on-plate` prints of the model itself in the bottom layers, at this layer height: the
        // printer's count less the typical height correction's layers, which go under the model.
        const int under = heightCorrectionLayers(kDefaultHeightCorrection, cfg.layer_height);
        cfg.plate_hold_height =
            std::max(0, PrinterProfile::saturn4Ultra16k().bottom_layers - under) * cfg.layer_height;
        r["on_plate"] = true;
    }
}

struct PointsOpts {
    double density = 1.0;
    GenCli gen;
    std::string cosmetic, points_in, edits, out = "points.json", ply, report;
    bool no_prune = false;
    std::string strategy = "greedy";
};

int cmdPoints(const std::string& path, const PlacementOpts& place, double layer_h, const PointsOpts& o) {
    json r;
    TriangleMesh mesh = loadPlaced(path, place, &r);
    SupportConfig cfg;
    cfg.layer_height = layer_h;
    cfg.coverage.density = o.density;
    applySettings(o.gen, cfg, nullptr, r);
    CosmeticSpec cosmetic;
    if (!o.cosmetic.empty()) cosmetic = CosmeticSpec::fromJson(json::parse(std::ifstream(o.cosmetic)));
    PointGenOptions opts;
    opts.prune = !o.no_prune;
    if (o.strategy == "firstfit") opts.strategy = CoverStrategy::FirstFit;
    else if (o.strategy != "greedy") throw std::runtime_error("--strategy must be greedy or firstfit");
    opts.cosmetic = &cosmetic;
    if (!o.edits.empty()) {
        if (o.points_in.empty()) throw std::runtime_error("--edits needs --points-in (the points.json the ids refer to)");
        const auto previous = pointsFromJson(json::parse(std::ifstream(o.points_in)));
        opts.manual = applyEdits(json::parse(std::ifstream(o.edits)), previous, cosmetic);
    } else if (!o.points_in.empty()) {
        // Keep the user's manual points from a previous run.
        for (const auto& p : pointsFromJson(json::parse(std::ifstream(o.points_in))))
            if (p.category == PointCategory::Manual) opts.manual.push_back(p);
    }
    opts.relieve = true;
    const PointGenResult res = generateSupportPoints(mesh, cfg, opts);

    json out = pointsToJson(res.points);
    out["placement"] = placementJson(place, o.gen.on_plate, layer_h);
    out["source"] = path;
    std::ofstream(o.out) << out.dump(1) << "\n";
    if (!o.ply.empty()) writePointsPly(o.ply, res.points);

    const auto& st = res.stats;
    json counts = json::object();
    for (const auto& p : res.points) counts[categoryName(p.category)] = counts.value(categoryName(p.category), 0) + 1;
    double cap = 0;
    for (const auto& p : res.points) cap += cfg.capacity.capacity(p.tip_diameter);
    r["file"] = path;
    r["points"] = res.points.size();
    r["by_category"] = counts;
    r["total_capacity_mm2"] = cap;
    r["stats"] = {{"layers", st.layers},
                  {"parts", st.parts},
                  {"islands", st.islands},
                  {"samples", st.samples},
                  {"uncovered_samples", st.uncovered},
                  {"tiny_islands_skipped", st.tiny_islands_skipped},
                  {"cavity_samples_skipped", st.cavity_samples_skipped},
                  {"suction_cups", st.suction_cups},
                  {"resin_traps", st.resin_traps},
                  {"capacity_deficit_layers", st.capacity_deficits},
                  {"before_pruning", st.greedy_points},
                  {"pruned", st.pruned},
                  {"closing_gaps_judged", st.closings_judged},
                  {"closing_gaps_holding_themselves_up", st.closings_held},
                  {"closing_underside_without_tips_mm2", st.closing_area},
                  {"peak_layer_area_mm2", st.peak_layer_area},
                  {"peak_layer", st.peak_layer},
                  {"seconds", st.seconds}};
    json warnings = json::array();
    for (const auto& w : res.warnings) {
        json one = {{"code", w.code}, {"message", w.message}, {"layer", w.layer}, {"at", {w.where.x, w.where.y, w.where.z}}};
        if (!w.values.empty()) one["values"] = w.values;
        warnings.push_back(one);
    }
    r["warnings"] = warnings;
    r["output"] = o.out;
    if (!o.report.empty()) std::ofstream(o.report) << r.dump(2) << "\n";
    json brief = r;
    if (brief["warnings"].size() > 8) {
        brief["warnings_shown"] = 8;
        brief["warnings"] = json(std::vector<json>(r["warnings"].begin(), r["warnings"].begin() + 8));
    }
    std::cout << brief.dump(2) << "\n";
    return 0;
}

int cmdRender(const std::string& path, const PlacementOpts& place, const std::string& points_path,
              const std::string& out, double az, double el, int size) {
    TriangleMesh mesh = loadPlaced(path, place);
    std::vector<SupportPoint> pts;
    if (!points_path.empty()) pts = pointsFromJson(json::parse(std::ifstream(points_path)));
    RenderView v;
    v.azimuth_deg = az;
    v.elevation_deg = el;
    v.size = size;
    renderPreview(out, mesh, pts, v);
    std::cout << json{{"png", out}, {"points", pts.size()}}.dump() << "\n";
    return 0;
}

struct SupportOpts {
    std::string points_in, out = "supported.stl", supports_only, report, preview, raft = "pads";
    bool no_validate = false;
    bool no_merge = false;
};

// A points file records the placement it was made for. Without an explicit
// placement on the command line, `support --points` adopts it; an explicit,
// different placement is an error (the points would float off the model).
PlacementOpts placementFor(const json& points_file, PlacementOpts place, bool place_given, bool& on_plate) {
    if (!points_file.contains("placement")) return place;
    const json& pl = points_file["placement"];
    PlacementOpts f = place;
    if (pl.contains("rotate")) f.rotate = pl["rotate"].get<std::vector<double>>();
    if (pl.contains("elevate")) f.elevate = pl["elevate"].get<double>();
    if (pl.contains("scale")) f.scale = pl["scale"].get<double>();
    const bool f_on_plate = pl.value("on_plate", false);
    if (!place_given) {
        on_plate = on_plate || f_on_plate;
        return f;
    }
    auto same = [](double a, double b) { return std::abs(a - b) <= 1e-9 * std::max(1.0, std::abs(a)); };
    bool differs = !same(f.elevate, place.elevate) || !same(f.scale, place.scale);
    for (int i = 0; i < 3; ++i) differs = differs || !same(f.rotate[i], place.rotate[i]);
    if (differs)
        throw std::runtime_error("these points were made for --rotate " + std::to_string(f.rotate[0]) + " " +
                                 std::to_string(f.rotate[1]) + " " + std::to_string(f.rotate[2]) + " --elevate " +
                                 std::to_string(f.elevate) + " --scale " + std::to_string(f.scale) +
                                 "; pass the same placement or leave it out");
    return place;
}

int cmdSupport(const std::string& path, PlacementOpts place, double layer_h, PointsOpts popts, const SupportOpts& o,
               bool place_given) {
    const PrinterProfile printer = PrinterProfile::saturn4Ultra16k();
    json r;
    json points_file;
    if (!o.points_in.empty()) {
        std::ifstream in(o.points_in);
        if (!in) throw std::runtime_error("cannot open " + o.points_in);
        points_file = json::parse(in);
        place = placementFor(points_file, place, place_given, popts.gen.on_plate);
        if (popts.gen.on_plate) place.elevate = 0;
    }
    TriangleMesh mesh = loadPlaced(path, place, &r);
    std::vector<SupportPoint> pts;
    SupportConfig cfg;
    cfg.layer_height = layer_h;
    cfg.coverage.density = popts.density;
    TreeConfig tc;
    applySettings(popts.gen, cfg, &tc, r);
    tc.merge_pillars = !o.no_merge;
    if (o.raft == "none") tc.raft = RaftStyle::None;
    else if (o.raft == "full") tc.raft = RaftStyle::Full;
    else if (o.raft != "pads") throw std::runtime_error("--raft must be pads, full or none");
    // The raft must cover the long-exposure layers at this layer height.
    const double min_raft = minRaftThickness(printer.bottom_layers, printer.transition_layers, layer_h);
    std::shared_ptr<const LayerStack> layers;  // the planner's, reused by the check of dropped tips
    if (!o.points_in.empty()) {
        pts = pointsFromJson(points_file);
    } else {
        CosmeticSpec cosmetic;
        if (!popts.cosmetic.empty()) cosmetic = CosmeticSpec::fromJson(json::parse(std::ifstream(popts.cosmetic)));
        PointGenOptions opts;
        opts.cosmetic = &cosmetic;
        opts.relieve = true;
        // (Each tip's own load is worked out with the supports the tips would get.)
        opts.support_lengths = [&](const std::vector<SupportPoint>& p) { return supportLengthsOnModel(mesh, p, tc, min_raft); };
        const PointGenResult res = generateSupportPoints(mesh, cfg, opts);
        pts = res.points;
        layers = res.analysis.layers;
        r["point_stats"] = {{"uncovered_samples", res.stats.uncovered},
                            {"capacity_deficit_layers", res.stats.capacity_deficits},
                            {"small_islands_skipped", res.stats.tiny_islands_skipped},
                            {"suction_cups", res.stats.suction_cups},
                            {"resin_traps", res.stats.resin_traps},
                            {"tips_added_beside_overloaded_ones", res.stats.relief_added},
                            {"tips_made_bigger_instead", res.stats.relief_upgraded},
                            {"rounds_of_working_out_loads", res.stats.relief_rounds},
                            {"tips_still_over_their_load", res.stats.relief_left},
                            {"closing_gaps_judged", res.stats.closings_judged},
                            {"closing_gaps_holding_themselves_up", res.stats.closings_held},
                            {"closing_underside_without_tips_mm2", res.stats.closing_area}};
        json w = json::array();
        for (const auto& x : res.warnings) w.push_back({{"code", x.code}, {"message", x.message}});
        r["point_warnings"] = w;
        json pj = pointsToJson(pts);
        pj["placement"] = placementJson(place, popts.gen.on_plate, layer_h);
        pj["source"] = path;
        std::ofstream(o.out + ".points.json") << pj.dump(1) << "\n";
    }
    const SupportTree tree = buildSupportTree(mesh, pts, tc, min_raft);
    const TriangleMesh sup = tree.mesh(tc);
    {
        StlWriter w(o.out);
        w.add(mesh);
        w.add(sup);
        w.close();
    }
    if (!o.supports_only.empty()) writeStl(o.supports_only, sup);

    size_t anchors = 0;
    for (const auto& P : tree.pillars) anchors += P.on_model;
    json counts = json::object();
    for (const auto& w : tree.warnings) counts[w.code] = counts.value(w.code, 0) + 1;
    const BBox3 b = [&] { BBox3 bb = mesh.bbox(); bb.extend(sup.bbox()); return bb; }();
    r["file"] = path;
    r["output"] = o.out;
    r["points"] = pts.size();
    r["heads"] = tree.heads.size();
    r["pillars"] = tree.pillars.size();
    r["trunks_on_raft"] = tree.trunks();
    r["columns_folded"] = tree.folded;
    r["branches"] = tree.branches.size();
    r["pillars_on_model"] = anchors;
    r["stubs_on_model"] = tree.stubs.size();
    r["smaller_heads"] = tree.smaller_heads;  // built smaller than planned: the planned size had no way down
    r["moved_heads"] = tree.moved_heads;      // built a little way across the same face, for the same reason
    r["bridges"] = tree.bridges.size();
    r["braces"] = tree.braces.size();
    r["braces_skipped_no_trap"] = tree.braces_skipped_trap;
    r["dropped_points"] = tree.dropped_points;
    r["raft_thickness"] = tree.raft_top;
    r["support_triangles"] = sup.faceCount();
    r["support_volume_ml"] = sup.volume() / 1000.0;  // every piece added up, overlaps again: an upper bound
    r["fits_printer"] = printer.fitsXY(b.min.x, b.min.y) && printer.fitsXY(b.max.x, b.max.y) && b.max.z <= printer.build_z;
    r["tree_warnings"] = counts;
    if (!o.no_validate) {
        const ValidationReport v = validateSupported(mesh, sup, layer_h, cfg.link_grow, cfg.absorb_island_area,
                                                     printer.pixelX() * printer.pixelY(), JobControl::none(),
                                                     cfg.on_plate ? cfg.plate_hold_height : 0.0);
        // The supports' resin, overlaps once: the print's layers less the model's own.
        const double model_mm3 = layers && std::abs(layers->layer_height - layer_h) < 1e-9
                                     ? layersVolume(*layers)
                                     : layersVolume(sliceModel(mesh, layer_h));
        r["support_resin_ml"] = std::max(0.0, v.volume - model_mm3) / 1000.0;
        json fl = json::array();
        for (const auto& f : v.floating)
            if (fl.size() < 20) fl.push_back({{"layer", f.layer}, {"z", f.z}, {"area_mm2", f.area}, {"at", {f.at.x, f.at.y}}});
        // Tips the tree could not build: what only they held has nothing now.
        DropCheck drops;
        if (tree.dropped_points > 0) {
            std::vector<SupportPoint> built, dropped;
            splitByTree(tree, pts, built, dropped);
            PointGenOptions po;
            po.layers = layers;
            drops = checkDroppedTips(mesh, cfg, built, dropped, po);
        }
        // Supports that stand on the model hold a ceiling up, but add nothing
        // to what holds the print on the raft.
        size_t short_from_raft = 0;
        {
            std::vector<SupportPoint> from_raft;
            std::vector<TiedTip> tied;
            splitByFooting(tree, pts, from_raft, tied);
            PointGenOptions po;
            po.layers = layers;
            short_from_raft = layersShortOfRaftHold(mesh, cfg, from_raft, tied, po);
        }
        json at = json::array();
        for (const Vec3& p : drops.at)
            if (at.size() < 20) at.push_back({p.x, p.y, p.z});
        r["validation"] = {{"layers", v.layers},
                           {"plate_contacts", v.first_layer_islands},
                           {"held_by_plate_above_first_layer", v.plate_held},
                           {"floating_islands", v.floating.size()},
                           {"small_floating_islands", v.small_floating},
                           {"subpixel_slivers", v.subpixel},
                           {"first_floating", fl},
                           {"unsupported", {{"tips", drops.tips},
                                            {"samples", drops.samples},
                                            {"short_layers", drops.short_layers},
                                            {"short_layers_from_raft", short_from_raft},
                                            {"first_tips_at", at}}}};
    }
    if (!o.preview.empty()) {
        RenderView view;
        renderPreview(o.preview, mesh, pts, view, &sup);
        r["preview"] = o.preview;
    }
    if (!o.report.empty()) std::ofstream(o.report) << r.dump(2) << "\n";
    std::cout << r.dump(2) << "\n";
    return 0;
}

struct StabilityCli {
    std::string points_in, points_out, report, picture, raft = "pads";
    bool no_merge = false, all_tips = false;
    int replays = 500;
    double resin = -1, steepness = -1, cup_pull = -1, shape = -1;
    // The replay's own assumptions, for trying other values on the same supports (the planner keeps its own).
    double slab = -1, share_reach = -1, skin_reach = -1, edge_reach = -1, tip_margin = -1;
    long long seed = -1;
    unsigned threads = 0;
};

// Supports as `support` makes them, then: what each layer's pull does to the
// print so far, and how likely each part of it is not to print.
int cmdStability(const std::string& path, PlacementOpts place, double layer_h, PointsOpts popts, const StabilityCli& o,
                 bool place_given) {
    const PrinterProfile printer = PrinterProfile::saturn4Ultra16k();
    json r;
    json points_file;
    if (!o.points_in.empty()) {
        std::ifstream in(o.points_in);
        if (!in) throw std::runtime_error("cannot open " + o.points_in);
        points_file = json::parse(in);
        place = placementFor(points_file, place, place_given, popts.gen.on_plate);
        if (popts.gen.on_plate) place.elevate = 0;
    }
    const TriangleMesh mesh = loadPlaced(path, place, &r);
    SupportConfig cfg;
    cfg.layer_height = layer_h;
    cfg.coverage.density = popts.density;
    TreeConfig tc;
    applySettings(popts.gen, cfg, &tc, r);
    tc.merge_pillars = !o.no_merge;
    if (o.raft == "none") tc.raft = RaftStyle::None;
    else if (o.raft == "full") tc.raft = RaftStyle::Full;
    else if (o.raft != "pads") throw std::runtime_error("--raft must be pads, full or none");
    const double min_raft = minRaftThickness(printer.bottom_layers, printer.transition_layers, layer_h);
    std::vector<SupportPoint> pts;
    std::shared_ptr<const LayerStack> model_layers;
    std::shared_ptr<const IslandGraph> model_parts;
    if (!o.points_in.empty()) {
        pts = pointsFromJson(points_file);
        model_layers = std::make_shared<const LayerStack>(sliceModel(mesh, layer_h));
    } else {
        CosmeticSpec cosmetic;
        if (!popts.cosmetic.empty()) cosmetic = CosmeticSpec::fromJson(json::parse(std::ifstream(popts.cosmetic)));
        PointGenOptions opts;
        opts.cosmetic = &cosmetic;
        opts.relieve = true;
        opts.support_lengths = [&](const std::vector<SupportPoint>& p) { return supportLengthsOnModel(mesh, p, tc, min_raft); };
        const PointGenResult res = generateSupportPoints(mesh, cfg, opts);
        pts = res.points;
        model_layers = res.analysis.layers;
        model_parts = res.analysis.islands;
        if (!o.points_out.empty()) {  // to replay the same supports again with --points
            json pj = pointsToJson(pts);
            pj["placement"] = placementJson(place, popts.gen.on_plate, layer_h);
            pj["source"] = path;
            std::ofstream(o.points_out) << pj.dump(1) << "\n";
        }
        r["planning"] = {{"seconds", res.stats.seconds},
                         {"tips_added_beside_overloaded_ones", res.stats.relief_added},
                         {"tips_made_bigger_instead", res.stats.relief_upgraded},
                         {"rounds_of_working_out_loads", res.stats.relief_rounds},
                         {"tips_still_over_their_load", res.stats.relief_left},
                         {"closing_gaps_judged", res.stats.closings_judged},
                         {"closing_gaps_holding_themselves_up", res.stats.closings_held},
                         {"closing_underside_without_tips_mm2", res.stats.closing_area}};
    }
    const SupportTree tree = buildSupportTree(mesh, pts, tc, min_raft);
    const TriangleMesh sup = tree.mesh(tc);
    const LayerStack sup_layers = sup.empty() ? LayerStack{} : sliceModel(sup, layer_h);
    const LayerStack print = sup.empty() ? *model_layers : unionLayers(*model_layers, sup_layers);

    StabilityInput in;
    in.print = &print;
    in.model = model_layers.get();
    if (!sup.empty()) in.supports = &sup_layers;
    in.model_graph = model_parts;
    for (const Head& h : tree.heads) in.tips.push_back({h.contact, h.spec.tip_diameter});
    // A support that stands on the model does so on a tip turned upside
    // down; a stub (where no head fits) is as wide as its tip at both ends.
    for (const Pillar& p : tree.pillars)
        if (p.on_model) in.tips.push_back({p.anchor_contact, p.foot_tip, true});
    for (const Rod& s : tree.stubs) in.tips.push_back({s.b, s.diameter, true});
    StabilityConfig sc = stabilityConfig(cfg);
    sc.replays = o.replays;
    sc.threads = o.threads;
    // Each as typed (the options refuse what the replay can't use); -1: not given.
    if (o.resin >= 0) sc.bulk_factor = o.resin;
    if (o.steepness >= 0) sc.steepness = o.steepness;
    if (o.cup_pull >= 0) sc.cup_pull = o.cup_pull;
    if (o.shape >= 0) sc.shape_effect = o.shape;
    if (o.slab >= 0) sc.slab = o.slab;
    if (o.share_reach >= 0) sc.share_reach = o.share_reach;
    if (o.skin_reach >= 0) sc.skin_half_reach = o.skin_reach;
    if (o.edge_reach >= 0) sc.skin_edge_reach = o.edge_reach;
    if (o.tip_margin >= 0) sc.usable_fraction = o.tip_margin;
    if (o.seed >= 0) sc.seed = static_cast<std::uint64_t>(o.seed);
    const StabilityResult res = analyzeStability(in, sc);

    r["file"] = path;
    r["placement"] = placementJson(place, popts.gen.on_plate, layer_h);
    r["points"] = pts.size();
    r["heads"] = tree.heads.size();
    r["dropped_points"] = tree.dropped_points;
    r["stability"] = stabilityJson(res, sc);
    if (o.all_tips) {
        json all = json::array();
        for (const TipRisk& t : res.tips)
            all.push_back({{"at", {t.at.x, t.at.y, t.at.z}}, {"upside_down", t.foot}, {"touches_mm2", t.area},
                           {"load_mm2", t.load}, {"near_mm2", t.near}, {"half_let_go_at_mm2", t.holds},
                           {"chance", t.chance}, {"layer", t.at_layer}});
        r["stability"]["every_tip"] = std::move(all);
    }
    if (!o.picture.empty()) {
        int w = 0, h = 0;
        const std::vector<std::uint8_t> rgb = stabilityPicture(res, w, h);
        if (w > 0) writePngRgb(o.picture, w, h, rgb);
        r["picture"] = o.picture;
        r["picture_key"] = "Seen through from the front (left) and the side (right), plate at the bottom. Top row: "
                           "chance of not printing. Bottom row: chance that a break starts there, listed places "
                           "marked. Light grey supports, grey model under 1 %, yellow 1-5 %, orange 5-20 %, red "
                           "20-50 %, dark red over 50 %.";
    }
    if (!o.report.empty()) std::ofstream(o.report) << r.dump(2) << "\n";
    // On the terminal, without the per-layer list.
    r["stability"].erase("closeness_by_layer");
    std::cout << r.dump(2) << "\n";
    return 0;
}

struct OrientCli {
    int directions = 64, finalists = 6, top = 3;
    std::vector<double> visible_from;  // flattened triples, model frame
    std::string preview_dir;
    GenCli gen;
};

int cmdOrient(const std::string& path, const PlacementOpts& place, double layer_h, const OrientCli& o) {
    TriangleMesh mesh = loadModel(path).mesh;
    Transform base;
    for (int i = 0; i < 3; ++i) base.m[i][i] = place.scale;
    base = base.then(Transform::rotationXYZ(place.rotate[0], place.rotate[1], place.rotate[2]));
    mesh.transform(base);
    OrientOptions opt;
    opt.directions = o.directions;
    opt.finalists = o.finalists;
    opt.elevation = place.elevate;
    opt.cfg.layer_height = layer_h;
    json settings_report;
    applySettings(o.gen, opt.cfg, nullptr, settings_report);
    if (o.gen.on_plate) opt.elevation = 0;
    for (size_t i = 0; i + 2 < o.visible_from.size(); i += 3)
        opt.visible_from.push_back({o.visible_from[i], o.visible_from[i + 1], o.visible_from[i + 2]});
    const auto res = searchOrientations(mesh, opt);
    const Transform rot_only = Transform::rotationXYZ(place.rotate[0], place.rotate[1], place.rotate[2]);
    json list = json::array();
    json input;
    int shown = 0;
    for (const auto& c : res) {
        if (!c.evaluated) break;
        // One --rotate that reproduces this orientation from the original file.
        const Vec3 e = eulerXYZ(rot_only.then(c.rotation));
        json j{{"rotate", {std::round(e.x * 100) / 100, std::round(e.y * 100) / 100, std::round(e.z * 100) / 100}},
               {"points", c.points},
               {"island_points", c.islands},
               {"cosmetic_points", c.cosmetic_points},
               {"peak_layer_area_mm2", std::round(c.peak_area)},
               {"height_mm", std::round(c.height * 10) / 10},
               {"uncovered", c.uncovered},
               {"capacity_deficit_layers", c.capacity_deficits},
               {"score", std::round(c.score * 1000) / 1000},
               {"input_orientation", c.is_input}};
        if (c.is_input) input = j;
        if (shown < o.top) {
            list.push_back(j);
            if (!o.preview_dir.empty()) {
                // The same placement (lift or on-plate) and the very points the
                // search scored.
                std::filesystem::create_directories(o.preview_dir);
                TriangleMesh m = mesh;
                m.transform(c.rotation);
                placeOnPlate(m, {0, 0, 0}, opt.elevation);
                RenderView v;
                const std::string png = (std::filesystem::path(o.preview_dir) / ("orient_" + std::to_string(shown + 1) + ".png")).string();
                renderPreview(png, m, c.support_points, v);
                list.back()["preview"] = png;
            }
            ++shown;
        }
    }
    json r{{"file", path}, {"candidates", res.size()}, {"best", list}, {"input", input}};
    for (const char* k : {"profile", "profile_notes", "peel", "on_plate"})
        if (settings_report.contains(k)) r[k] = settings_report[k];
    std::cout << r.dump(2) << "\n";
    return 0;
}

struct ABCli {
    int copies = 8, seed = 1;
    std::string out = "abplate";
};

int cmdABPlate(const std::string& path, const PlacementOpts& place, double layer_h, const PointsOpts& popts,
               const ABCli& o) {
    const PrinterProfile printer = PrinterProfile::saturn4Ultra16k();
    json r;
    TriangleMesh mesh = loadPlaced(path, place, &r);
    SupportConfig cfg;
    cfg.layer_height = layer_h;
    cfg.coverage.density = popts.density;
    TreeConfig tc;
    applySettings(popts.gen, cfg, &tc, r);
    const double min_raft = minRaftThickness(printer.bottom_layers, printer.transition_layers, layer_h);
    PointGenOptions popt;
    popt.relieve = true;
    popt.support_lengths = [&](const std::vector<SupportPoint>& p) { return supportLengthsOnModel(mesh, p, tc, min_raft); };
    const PointGenResult res = generateSupportPoints(mesh, cfg, popt);
    const SupportTree tree = buildSupportTree(mesh, res.points, tc, min_raft);
    const TriangleMesh sup = tree.mesh(tc);
    ABPlateOptions ao;
    ao.copies = o.copies;
    ao.seed = static_cast<uint32_t>(o.seed);
    const ABPlate plate = makeABPlate(mesh, sup, printer, ao);
    writeStl(o.out + "_A.stl", plate.supported);
    writeStl(o.out + "_B.stl", plate.bare);
    std::ofstream(o.out + ".json") << plate.manifest.dump(2) << "\n";
    std::ofstream(o.out + ".results.csv") << plate.csv;
    size_t a = 0;
    for (const auto& c : plate.manifest["copies"]) a += c["arm"] == "A";
    r["file"] = path;
    r["copies"] = o.copies;
    r["arm_A"] = a;
    r["arm_B"] = static_cast<size_t>(o.copies) - a;
    r["points_per_copy"] = res.points.size();
    r["grid"] = {{"rows", plate.rows}, {"cols", plate.cols}};
    r["files"] = {o.out + "_A.stl", o.out + "_B.stl", o.out + ".json", o.out + ".results.csv"};
    std::cout << r.dump(2) << "\n";
    return 0;
}

struct GooCli {
    std::string out = "out.goo", settings_from;
    double exposure = -1, bottom_exposure = -1;
    int bottom_layers = -1, transition_layers = -1, aa = 1;
    bool flip_x = false, flip_y = false;
    unsigned threads = 0;
    bool on_plate = false;              // the model stands on the plate: add the height correction
    double height_correction = 0.10;    // mm, used with on_plate
};

int cmdGoo(const std::string& path, double layer_h, const GooCli& o) {
    const PrinterProfile printer = PrinterProfile::saturn4Ultra16k();
    TriangleMesh mesh = readMesh(path);
    int cavities = 0;
    mesh.orientShellsOutward(&cavities);
    const BBox3 b = mesh.bbox();
    json r;
    r["file"] = path;
    if (b.min.z < -1e-6 || !printer.fitsXY(b.min.x, b.min.y) || !printer.fitsXY(b.max.x, b.max.y))
        r["warning"] = "model extends below the plate or outside the printable area; it is used as is "
                       "(use the STL written by `fruitslicer support`, which is already placed)";
    GooPrintRequest req;
    req.layer_height = layer_h;
    GooFileInfo sample;
    if (!o.settings_from.empty()) {
        sample = readGoo(o.settings_from);
        req.settings_from = &sample.header;
        r["settings_from"] = o.settings_from;
    }
    req.exposure = o.exposure;
    req.bottom_exposure = o.bottom_exposure;
    req.bottom_layers = o.bottom_layers;
    req.transition_layers = o.transition_layers;
    req.flip_x = o.flip_x;
    req.flip_y = o.flip_y;
    const GooPrintSetup setup = buildGooSetup(printer, req);
    const GooHeader& h = setup.header;
    const RasterGrid& grid = setup.grid;
    if (!setup.notes.empty()) r["layer_height_note"] = setup.notes.front();
    GooExportOptions eo;
    eo.aa_levels = o.aa;
    eo.threads = o.threads;
    GooExportResult res;
    if (o.on_plate) {
        // Standing on the plate: the printer squashes the first layers, so
        // copies of the first layer go under the model (whole layers).
        const double lh = gooLayerHeight(h);
        const int base = heightCorrectionLayers(o.height_correction, lh);
        LayerStack layers = sliceModel(mesh, lh, nullptr, o.threads);
        addBaseLayers(layers, base);
        res = exportGooLayers(layers, &mesh, h, grid, eo, o.out);
        r["height_correction"] = {{"mm", base * lh}, {"layers", base}};
    } else {
        res = exportGoo(mesh, h, grid, eo, o.out);
    }
    r["output"] = o.out;
    r["layers"] = res.layers;
    r["bytes"] = res.bytes;
    r["volume_ml"] = res.volume_mm3 / 1000.0;
    r["print_time_h"] = res.print_time_s / 3600.0;
    r["seconds"] = res.seconds;
    r["header"] = {{"version", h.version},
                   {"printer_name", h.printer_name},
                   {"anti_aliasing", o.aa <= 1 ? json("off") : json(o.aa)},
                   {"mirror", {grid.mirror_x, grid.mirror_y}},
                   {"layer_height", h.layer_height},
                   {"exposure_s", h.print.exposure},
                   {"bottom_exposure_s", h.print.bottom_exposure},
                   {"bottom_layers", h.print.bottom_layers},
                   {"transition_layers", h.print.transition_layers},
                   {"wait_after_retract_s", h.print.wait_after_retract}};
    r["unverified"] = "image orientation: compare with SatelLite's slice of `fruitslicer coupon orientation` "
                      "using `fruitslicer goo-compare` before printing";
    if (o.aa > 1)
        r["warning_aa"] = "grey (anti-aliased) pixels are untested on the Saturn 4 Ultra 16K; SatelLite's file "
                          "uses pure black/white";
    std::cout << r.dump(2) << "\n";
    return 0;
}

int cmdGooInfo(const std::string& path, bool decode) {
    const GooFileInfo f = readGoo(path);
    const GooHeader& h = f.header;
    const GooPrintSettings& p = h.print;
    json r;
    r["file"] = path;
    r["version"] = h.version;
    r["software"] = h.software_name + " " + h.software_version;
    r["file_time"] = h.file_time;
    r["printer_name"] = h.printer_name;
    r["printer_type"] = h.printer_type;
    r["profile_name"] = h.profile_name;
    r["aa_level"] = h.aa_level;
    r["grey_level"] = h.grey_level;
    r["blur_level"] = h.blur_level;
    r["grayscale_8bit"] = h.grayscale_8bit;
    r["resolution"] = {h.res_x, h.res_y};
    r["mirror"] = {h.mirror_x, h.mirror_y};
    r["size_mm"] = {h.size_x, h.size_y, h.size_z};
    r["layer_height"] = h.layer_height;
    r["layer_count"] = h.layer_count;
    r["layer_offset"] = h.layer_offset;
    r["print_time_s"] = h.print_time;
    r["volume_mm3"] = h.volume;
    r["weight_g"] = h.weight;
    r["print"] = {{"exposure", p.exposure},
                  {"bottom_exposure", p.bottom_exposure},
                  {"bottom_layers", p.bottom_layers},
                  {"transition_layers", p.transition_layers},
                  {"delay_mode_static", p.delay_mode_static},
                  {"turn_off_time", p.turn_off_time},
                  {"bottom_waits", {p.bottom_wait_before_lift, p.bottom_wait_after_lift, p.bottom_wait_after_retract}},
                  {"waits", {p.wait_before_lift, p.wait_after_lift, p.wait_after_retract}},
                  {"bottom_lift", {p.bottom_lift_distance, p.bottom_lift_speed, p.bottom_lift2_distance, p.bottom_lift2_speed}},
                  {"lift", {p.lift_distance, p.lift_speed, p.lift2_distance, p.lift2_speed}},
                  {"bottom_retract", {p.bottom_retract_distance, p.bottom_retract_speed, p.bottom_retract2_distance, p.bottom_retract2_speed}},
                  {"retract", {p.retract_distance, p.retract_speed, p.retract2_distance, p.retract2_speed}},
                  {"pwm", {p.bottom_pwm, p.pwm}},
                  {"advance_mode", p.advance_mode}};
    r["footer_ok"] = f.footer_ok;
    auto def = [](const GooLayerDef& d) {
        return json{{"z", d.z}, {"exposure", d.exposure}, {"lift", {d.lift_distance, d.lift_speed}},
                    {"retract", {d.retract_distance, d.retract_speed}}, {"pwm", d.pwm}, {"pause", d.pause}};
    };
    if (!f.layers.empty()) {
        r["first_layer"] = def(f.layers.front());
        r["last_layer"] = def(f.layers.back());
    }
    uint64_t total = 0;
    size_t mx = 0;
    for (const auto& d : f.rle) {
        total += d.size();
        mx = std::max(mx, d.size());
    }
    r["rle_bytes"] = {{"total", total}, {"max_layer", mx}};
    if (decode) {
        const GooVerifyResult v = verifyGoo(path);
        if (!v.checksums_ok)
            throw std::runtime_error("layer " + std::to_string(v.first_bad_layer) + ": " + v.error);
        r["decoded"] = {{"checksums_ok", v.checksums_ok}, {"volume_mm3", v.volume_mm3},
                        {"distinct_grey_values", v.lit_values}};
    }
    std::cout << r.dump(2) << "\n";
    return 0;
}

int cmdGooCompare(const std::string& a_path, const std::string& b_path, double z) {
    const GooFileInfo a = readGoo(a_path), b = readGoo(b_path);
    const GooCompareResult c = compareGoo(a, b, z);
    json r;
    r["a"] = a_path;
    r["b"] = b_path;
    json hd = json::array();
    for (const auto& d : c.header) hd.push_back({{"field", d.field}, {"a", d.a}, {"b", d.b}});
    r["header_differences"] = hd;
    json sc = json::object();
    for (const auto& s : c.scores) sc[s.transform] = std::round(s.iou * 1000) / 1000;
    r["image"] = {{"layer_a", c.layer_a}, {"z_a", c.z_a}, {"layer_b", c.layer_b}, {"z_b", c.z_b},
                  {"lit_cells_a", c.cells_a}, {"lit_cells_b", c.cells_b}, {"iou", sc}, {"best", c.best}};
    const std::string verdict = verdictText(orientationVerdict(c));
    r["verdict"] = verdict;
    std::cout << r.dump(2) << "\n";
    return 0;
}

struct FitCli {
    std::vector<std::string> results;
    std::string out = "resin_profile.json", resin;
    double layer = 0, exposure = 0, temp = 0, fraction = 0.7;
};

int cmdFit(const FitCli& o) {
    std::vector<PlateResults> plates;
    for (const auto& csv : o.results) plates.push_back(loadPlateResults(manifestForResults(csv), csv));
    FitOptions fo;
    fo.resin = o.resin;
    fo.layer_height = o.layer;
    fo.exposure_s = o.exposure;
    fo.vat_temp_c = o.temp;
    fo.capacity_fraction = o.fraction;
    const json prof = fitProfile(plates, fo);
    std::ofstream(o.out) << prof.dump(2) << "\n";
    json brief = prof;
    brief.erase("fits");
    brief["written"] = o.out;
    std::cout << brief.dump(2) << "\n";
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    CLI::App app{"FruitSlicer — resin support generator (Elegoo Saturn 4 Ultra 16K)"};
    app.require_subcommand(1);

    std::string in_path;
    auto* info = app.add_subcommand("info", "Mesh statistics (shells, manifoldness, volume, minima)");
    info->add_option("model", in_path, "STL, OBJ or 3MF file")->required()->check(CLI::ExistingFile);

    std::string repair_out;
    auto* repair = app.add_subcommand("repair", "Report what loading repairs in a mesh, and save the repaired mesh");
    repair->add_option("model", in_path, "STL, OBJ or 3MF file")->required()->check(CLI::ExistingFile);
    repair->add_option("-o,--output", repair_out, "Write the repaired mesh here (STL)");

    PlacementOpts place;
    double layer_h = 0.05, png_px = 0.05;
    int every = 1;
    std::string png_dir, json_out;
    auto* slice = app.add_subcommand("slice", "Slice a placed model and report layers and islands");
    slice->add_option("model", in_path, "STL, OBJ or 3MF file")->required()->check(CLI::ExistingFile);
    addPlacement(slice, place);
    slice->add_option("--layer", layer_h, "Layer height (mm)");
    slice->add_option("--png-dir", png_dir, "Write debug PNGs of the layers here");
    slice->add_option("--png-px", png_px, "Debug PNG pixel size (mm)");
    slice->add_option("--every", every, "Only write every Nth layer PNG");
    slice->add_option("--json", json_out, "Write the full report (including islands) here");

    std::string coupon_kind = "overlap", coupon_out;  // default: <kind>_coupon.stl
    auto* coupon = app.add_subcommand("coupon", "Generate a test print");
    coupon->add_option("kind", coupon_kind, "Coupon kind: overlap | orientation | crowns | crowns-tall");
    coupon->add_option("-o,--output", coupon_out, "Output STL (default <kind>_coupon.stl)");
    coupon->add_option("--layer", layer_h, "Layer height for reference slices (mm)");
    coupon->add_option("--png-dir", png_dir, "Write reference slice PNGs here");

    std::string plate_kind, plate_out, manifest_out, csv_out;
    int seed = -1, replicates = 0;
    auto* calibrate = app.add_subcommand("calibrate", "Generate a calibration plate (tips, spacing, islands)");
    calibrate->add_option("kind", plate_kind, "Plate kind: tips | spacing | islands")->required();
    calibrate->add_option("-o,--output", plate_out, "Output STL")->required();
    calibrate->add_option("--manifest", manifest_out, "Manifest JSON (default: <output>.json)");
    calibrate->add_option("--csv", csv_out, "Results CSV template (default: <output>.results.csv)");
    calibrate->add_option("--seed", seed, "Layout shuffle seed");
    calibrate->add_option("--replicates", replicates, "Copies of each parameter combination");

    PointsOpts popts;
    auto* points = app.add_subcommand("points", "Generate support points (M1): coverage + capacity + islands");
    points->add_option("model", in_path, "STL, OBJ or 3MF file")->required()->check(CLI::ExistingFile);
    addPlacement(points, place);
    points->add_option("--layer", layer_h, "Layer height (mm)");
    points->add_option("--density", popts.density, "Support density (1 = default, >1 denser)");
    addGenOptions(points, popts.gen);
    points->add_option("--cosmetic", popts.cosmetic, "Cosmetic regions JSON (keep_out boxes, visible_from directions)");
    points->add_option("--points-in", popts.points_in, "Previous points.json (keeps its manual points; ids for --edits)");
    points->add_option("--edits", popts.edits, "Edits JSON (add / delete / move / resize)");
    points->add_option("-o,--output", popts.out, "Output points JSON");
    points->add_option("--ply", popts.ply, "Also write a coloured PLY of the points");
    points->add_option("--report", popts.report, "Write the full report JSON here");
    points->add_flag("--no-prune", popts.no_prune, "Skip reverse-delete pruning");
    points->add_option("--strategy", popts.strategy, "greedy (default) or firstfit (PrusaSlicer-style baseline)");

    std::string render_points, render_out = "preview.png";
    double az = 30, el = -35;
    int render_size = 900;
    auto* render = app.add_subcommand("render", "Preview PNG of the placed model and its support points");
    render->add_option("model", in_path, "STL, OBJ or 3MF file")->required()->check(CLI::ExistingFile);
    addPlacement(render, place);
    render->add_option("--points", render_points, "points.json to draw");
    render->add_option("-o,--output", render_out, "Output PNG");
    render->add_option("--azimuth", az, "View azimuth (deg)");
    render->add_option("--elevation", el, "View elevation (deg, negative = from below)");
    render->add_option("--size", render_size, "Image size (px)");

    SupportOpts sopts;
    auto* support = app.add_subcommand("support", "Generate points, heads, pillars and raft; write model + supports STL");
    support->add_option("model", in_path, "STL, OBJ or 3MF file")->required()->check(CLI::ExistingFile);
    addPlacement(support, place);
    support->add_option("--layer", layer_h, "Layer height (mm)");
    support->add_option("--density", popts.density, "Support density (1 = default)");
    addGenOptions(support, popts.gen);
    support->add_option("--cosmetic", popts.cosmetic, "Cosmetic regions JSON");
    support->add_option("--points", sopts.points_in, "Use these points (e.g. edited) instead of generating");
    support->add_option("-o,--output", sopts.out, "Output STL: model + supports");
    support->add_option("--supports-only", sopts.supports_only, "Also write the supports alone");
    support->add_option("--raft", sopts.raft, "pads (default), full or none");
    support->add_option("--report", sopts.report, "Report JSON");
    support->add_option("--preview", sopts.preview, "Preview PNG (from below)");
    support->add_flag("--no-validate", sopts.no_validate, "Skip the floating-island check");
    support->add_flag("--no-merge", sopts.no_merge, "Keep one pillar per head cluster (no branching trunks)");

    StabilityCli stcli;
    auto* stability = app.add_subcommand(
        "stability", "Replay the print layer by layer: what each layer's pull does to it, and what is likely not to print");
    stability->add_option("model", in_path, "STL, OBJ or 3MF file")->required()->check(CLI::ExistingFile);
    addPlacement(stability, place);
    stability->add_option("--layer", layer_h, "Layer height the print file will use (mm)");
    stability->add_option("--density", popts.density, "Support density (1 = default)");
    addGenOptions(stability, popts.gen);
    stability->add_option("--cosmetic", popts.cosmetic, "Cosmetic regions JSON");
    stability->add_option("--points", stcli.points_in, "Use these points (e.g. edited) instead of generating");
    stability->add_option("--raft", stcli.raft, "pads (default), full or none");
    stability->add_flag("--no-merge", stcli.no_merge, "Keep one pillar per head cluster (no branching trunks)");
    stability->add_option("--report", stcli.report, "Report JSON (with how close the weakest joint was, layer by layer)");
    stability->add_option("--picture", stcli.picture, "Picture PNG: the print seen through, coloured by chance");
    stability->add_option("--replays", stcli.replays, "Replays with strengths drawn at random (default 500; at least 1)")
        ->check(CLI::Range(1, 1000000));
    stability->add_option("--resin", stcli.resin,
                          "The model's own resin across layers, per mm2, as a multiple of a tip contact's "
                          "(default 1; NOT MEASURED; more than 0)")
        ->check(CLI::PositiveNumber);
    stability->add_option("--steepness", stcli.steepness,
                          "How sharply 'holds' turns into 'breaks' (default 7; published 5 to 11; 1 or more)")
        ->check(CLI::Range(1.0, 1000.0));
    stability->add_option("--cup-pull", stcli.cup_pull,
                          "Suction over a cup's opening as a multiple of the pull on resin (default 4; NOT MEASURED; 0: none)")
        ->check(CLI::NonNegativeNumber);
    stability->add_option("--shape-effect", stcli.shape,
                          "0 (default): pull by area alone; 1: thin outlines pull less (Pan et al. 2017)")
        ->check(CLI::Range(0.0, 1.0));
    stability->add_option("--threads", stcli.threads, "Worker threads (0 = all cores)");
    stability->add_option("--save-points", stcli.points_out, "Write the planned points here, to replay the same supports with --points");
    stability->add_flag("--all-tips", stcli.all_tips, "List every tip in the report, not only those that may let go");
    stability->add_option("--thin-slab", stcli.slab,
                          "Replay only: model under a patch this thick (mm) gives half its pull to the tips near it (default 2; NOT MEASURED; more than 0)")
        ->check(CLI::PositiveNumber);
    stability->add_option("--share-reach", stcli.share_reach,
                          "Replay only: how far a patch's pull spreads among tips where the model is 1 mm thick (mm; default 1.8; NOT MEASURED; more than 0)")
        ->check(CLI::PositiveNumber);
    stability->add_option("--skin-reach", stcli.skin_reach,
                          "Replay only: reach at which half of fresh skins between holds fail (mm; default from the planner's tip spacing; NOT MEASURED; 0: not judged)")
        ->check(CLI::NonNegativeNumber);
    stability->add_option("--edge-reach", stcli.edge_reach,
                          "Replay only: the same at a free edge, where a skin hangs off one side (mm; default from the planner's skin reach; NOT MEASURED; 0: not judged)")
        ->check(CLI::NonNegativeNumber);
    stability->add_option("--tip-margin", stcli.tip_margin,
                          "Replay only: the tip table as a share of the load at which half let go (default 1/3 built-in, 0.7 fitted; 0.05 to 1)")
        ->check(CLI::Range(0.05, 1.0));
    stability->add_option("--seed", stcli.seed, "Replay only: seed of the random strengths (default 1)");

    OrientCli ocli;
    auto* orient = app.add_subcommand("orient", "Search build orientations; prints the best --rotate values");
    orient->add_option("model", in_path, "STL, OBJ or 3MF file")->required()->check(CLI::ExistingFile);
    addPlacement(orient, place);
    orient->add_option("--layer", layer_h, "Layer height used to evaluate finalists (mm)");
    addGenOptions(orient, ocli.gen);
    orient->add_option("--directions", ocli.directions, "Candidate build directions");
    orient->add_option("--finalists", ocli.finalists, "Candidates evaluated with the full generator");
    orient->add_option("--top", ocli.top, "How many results to print");
    orient->add_option("--visible-from", ocli.visible_from,
                       "Cosmetic hint in the model's own frame: faces seen from this direction (x y z), repeatable")
        ->expected(3, 30);
    orient->add_option("--preview-dir", ocli.preview_dir, "Write a preview PNG for each printed result");

    ABCli abcli;
    auto* abplate = app.add_subcommand("abplate", "Same-plate A/B test: FruitSlicer-supported vs bare copies");
    abplate->add_option("model", in_path, "STL, OBJ or 3MF file")->required()->check(CLI::ExistingFile);
    addPlacement(abplate, place);
    abplate->add_option("--layer", layer_h, "Layer height (mm)");
    addGenOptions(abplate, popts.gen);
    abplate->add_option("--copies", abcli.copies, "Number of copies (split evenly between the arms)");
    abplate->add_option("--seed", abcli.seed, "Arm shuffle seed");
    abplate->add_option("-o,--output", abcli.out, "Output name prefix");

    GooCli gcli;
    auto* goo = app.add_subcommand("goo", "Write an Elegoo .goo print file from a placed, supported model");
    goo->add_option("model", in_path, "STL, OBJ or 3MF (e.g. the STL written by `fruitslicer support`)")
        ->required()
        ->check(CLI::ExistingFile);
    goo->add_option("-o,--output", gcli.out, "Output .goo");
    goo->add_option("--layer", layer_h, "Layer height (mm)");
    goo->add_option("--exposure", gcli.exposure, "Normal layer exposure (s)");
    goo->add_option("--bottom-exposure", gcli.bottom_exposure, "Bottom layer exposure (s)");
    goo->add_option("--bottom-layers", gcli.bottom_layers, "Number of bottom layers");
    goo->add_option("--transition-layers", gcli.transition_layers, "Layers ramping from bottom to normal exposure");
    goo->add_option("--aa", gcli.aa, "Anti-aliasing grey levels (1 = off, the default, as SatelLite; 8; 256 = full)");
    goo->add_option("--settings-from", gcli.settings_from, "Copy print settings and identity from this .goo (e.g. SatelLite's)")
        ->check(CLI::ExistingFile);
    goo->add_flag("--flip-x", gcli.flip_x, "Flip the image in X relative to the default orientation");
    goo->add_flag("--flip-y", gcli.flip_y, "Flip the image in Y relative to the default orientation");
    goo->add_flag("--on-plate", gcli.on_plate, "The model stands on the build plate (no raft): add the height correction");
    goo->add_option("--height-correction", gcli.height_correction,
                    "With --on-plate: height added under the model for the squashed first layers (mm, as whole layers; "
                    "0.10 is typical, not measured on your printer)")
        ->check(CLI::Range(0.0, kMaxHeightCorrection));
    goo->add_option("--threads", gcli.threads, "Worker threads (0 = all cores)");

    bool goo_decode = false;
    auto* gooinfo = app.add_subcommand("goo-info", "Show a .goo file's header and layer summary");
    gooinfo->add_option("file", in_path, ".goo file")->required()->check(CLI::ExistingFile);
    gooinfo->add_flag("--decode", goo_decode, "Decode every layer: verify checksums, measure volume and grey levels");

    std::string cmp_a, cmp_b;
    double cmp_z = -1;
    auto* goocmp = app.add_subcommand("goo-compare", "Compare two .goo files: header fields and image orientation");
    goocmp->add_option("a", cmp_a, "First .goo (e.g. FruitSlicer's)")->required()->check(CLI::ExistingFile);
    goocmp->add_option("b", cmp_b, "Second .goo (e.g. SatelLite's)")->required()->check(CLI::ExistingFile);
    goocmp->add_option("--z", cmp_z, "Compare the layers nearest this height (mm); default: half the shorter file");

    FitCli fcli;
    auto* fit = app.add_subcommand("fit", "Fit a resin profile from filled-in calibration result sheets");
    fit->add_option("results", fcli.results, "<plate>.stl.results.csv files (manifests are found next to them)")
        ->required()
        ->check(CLI::ExistingFile);
    fit->add_option("-o,--output", fcli.out, "Output resin profile JSON");
    fit->add_option("--resin", fcli.resin, "Resin name (recorded in the profile)");
    fit->add_option("--layer", fcli.layer, "Layer height the plates were printed at (mm)");
    fit->add_option("--exposure", fcli.exposure, "Normal exposure time (s)");
    fit->add_option("--temp", fcli.temp, "Vat temperature (°C)");
    fit->add_option("--fraction", fcli.fraction, "Usable share of the 50 % failure load (default 0.7)");

    CLI11_PARSE(app, argc, argv);
    try {
        if (*info) return cmdInfo(in_path);
        if (*repair) return cmdRepair(in_path, repair_out);
        if (*slice) return cmdSlice(in_path, place, layer_h, png_dir, png_px, every, json_out);
        if (*coupon) return cmdCoupon(coupon_kind, coupon_out, layer_h, png_dir);
        if ((*points || *support || *abplate || *stability) && popts.gen.on_plate) place.elevate = 0;
        if (*abplate) return cmdABPlate(in_path, place, layer_h, popts, abcli);
        if (*points) return cmdPoints(in_path, place, layer_h, popts);
        if (*orient) return cmdOrient(in_path, place, layer_h, ocli);
        if (*fit) return cmdFit(fcli);
        if (*goo) return cmdGoo(in_path, layer_h, gcli);
        if (*gooinfo) return cmdGooInfo(in_path, goo_decode);
        if (*goocmp) return cmdGooCompare(cmp_a, cmp_b, cmp_z);
        if (*support) {
            const bool place_given = support->count("--rotate") + support->count("--elevate") +
                                         support->count("--scale") > 0;
            return cmdSupport(in_path, place, layer_h, popts, sopts, place_given);
        }
        if (*stability) {
            const bool place_given = stability->count("--rotate") + stability->count("--elevate") +
                                         stability->count("--scale") > 0;
            return cmdStability(in_path, place, layer_h, popts, stcli, place_given);
        }
        if (*render) return cmdRender(in_path, place, render_points, render_out, az, el, render_size);
        if (*calibrate) return cmdCalibrate(plate_kind, plate_out, manifest_out, csv_out, seed, replicates);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
