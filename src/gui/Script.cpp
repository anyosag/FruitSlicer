// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "Script.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "App.h"
#include "SlicingSettings.h"
#include "Capture.h"
#include "Document.h"
#include "Format.h"
#include "Log.h"
#include "ShapeTools.h"
#include "calibration/CalibrationFit.h"
#include "calibration/CalibrationPlates.h"
#include "formats/GooExport.h"
#include "formats/GooSetup.h"
#include "mesh/Primitives.h"
#include "mesh/StlIO.h"
#include "view3d/Math.h"

#include <miniz.h>

namespace gui {

Script::Script(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open script " + path);
    const nlohmann::json j = nlohmann::json::parse(in);
    if (j.contains("size")) {
        width_ = j["size"][0].get<int>();
        height_ = j["size"][1].get<int>();
    }
    scale_ = j.value("scale", 1.0f);
    steps_ = j.at("steps");
}

namespace {

std::filesystem::path demoDir() {
    const auto dir = std::filesystem::temp_directory_path() / "fruitslicer-demo";
    std::filesystem::create_directories(dir);
    return dir;
}

// A 3MF package holding `m` (geometry only), to exercise the 3MF reader.
void writeDemo3mf(const std::string& path, const fruit::TriangleMesh& m) {
    std::string xml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<model unit=\"millimeter\" "
        "xmlns=\"http://schemas.microsoft.com/3dmanufacturing/core/2015/02\"><resources><object id=\"1\" "
        "type=\"model\"><mesh><vertices>";
    char b[160];
    for (const fruit::Vec3& v : m.vertices) {
        std::snprintf(b, sizeof b, "<vertex x=\"%.6f\" y=\"%.6f\" z=\"%.6f\"/>", v.x, v.y, v.z);
        xml += b;
    }
    xml += "</vertices><triangles>";
    for (const fruit::Face& f : m.faces) {
        std::snprintf(b, sizeof b, "<triangle v1=\"%d\" v2=\"%d\" v3=\"%d\"/>", f[0], f[1], f[2]);
        xml += b;
    }
    xml += "</triangles></mesh></object></resources><build><item objectid=\"1\"/></build></model>";
    const std::string rels =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Relationships "
        "xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"><Relationship "
        "Target=\"/3D/3dmodel.model\" Id=\"rel0\" "
        "Type=\"http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel\"/></Relationships>";
    mz_zip_archive z{};
    std::filesystem::remove(path);
    if (!mz_zip_writer_init_file(&z, path.c_str(), 0)) throw std::runtime_error("cannot write " + path);
    mz_zip_writer_add_mem(&z, "_rels/.rels", rels.data(), rels.size(), MZ_DEFAULT_COMPRESSION);
    mz_zip_writer_add_mem(&z, "3D/3dmodel.model", xml.data(), xml.size(), MZ_DEFAULT_COMPRESSION);
    mz_zip_writer_finalize_archive(&z);
    mz_zip_writer_end(&z);
}

// "@demo": the bracket; "@demo-big": six times larger (too deep for the
// plate); "@demo-3mf": the bracket as a 3MF file; "@demo-hollow": a 30 mm
// ball with a sealed hollow inside, under a 2 mm wall; "@demo-block": a plain 40 × 24 × 14 mm
// block; "@demo-shelf": a block with a shelf on one thin rib (for what may not print); "@demo-bar": a
// 13.4 × 154 × 10 mm rack bar with posts, lying along Y: deeper than the
// plate, but it fits turned a quarter.
std::string demoPath(const std::string& which) {
    // Brackets with faults for the repair: see demoFaultyModel.
    for (const char* kind : {"worn", "open", "loose"})
        if (which == std::string("@demo-") + kind) {
            const auto p = (demoDir() / (std::string(kind) + (kind == std::string("loose") ? " cube.stl" : " bracket.stl"))).string();
            fruit::writeStl(p, demoFaultyModel(kind));
            return p;
        }
    if (which == "@demo-hollow") {
        fruit::TriangleMesh m = fruit::makeSphere({0, 0, 15}, 15, 96);
        fruit::TriangleMesh v = fruit::makeSphere({0, 0, 15}, 13, 96);
        for (auto& f : v.faces) std::swap(f[1], f[2]);  // facing in: a void
        m.append(v);
        const auto p = (demoDir() / "sphere.stl").string();
        fruit::writeStl(p, m);
        return p;
    }
    if (which == "@demo-block") {  // a plain 40 × 24 × 14 mm block: one clean solid for Cut, Label and Combine
        const auto p = (demoDir() / "block.stl").string();
        fruit::writeStl(p, fruit::makeBox({0, 0, 0}, {40, 24, 14}));
        return p;
    }
    if (which == "@demo-shelf") {
        // A block with a shelf on one thin rib, reaching out past the block: with its own tips taken away
        // the shelf hangs on the rib alone (overlaps keep every shell closed).
        fruit::TriangleMesh m = fruit::makeBox({0, 0, 0}, {24, 16, 6});
        m.append(fruit::makeBox({20, 5, 5.5}, {21.5, 11, 10.5}));
        m.append(fruit::makeBox({20, 2, 10}, {36, 14, 11.6}));
        const auto p = (demoDir() / "shelf.stl").string();
        fruit::writeStl(p, m);
        return p;
    }
    if (which == "@demo-bar") {
        fruit::TriangleMesh m = fruit::makeBox({0, 0, 0}, {13.4, 154, 4});
        for (int i = 0; i < 9; ++i) {
            const double y = 6 + i * 17.5;  // posts overlap the bar, so every shell stays closed
            m.append(fruit::makeBox({3, y, 3.5}, {10.4, y + 6, 10}));
        }
        const auto p = (demoDir() / "rack bar.stl").string();
        fruit::writeStl(p, m);
        return p;
    }
    fruit::TriangleMesh m = demoModel();
    if (which == "@demo-big") {
        fruit::Transform t;
        for (auto& row : t.m)
            for (double& v : row) v *= 6;
        m.transform(t);
        const auto p = (demoDir() / "big bracket.stl").string();
        fruit::writeStl(p, m);
        return p;
    }
    if (which == "@demo-3mf") {
        const auto p = (demoDir() / "bracket.3mf").string();
        writeDemo3mf(p, m);
        return p;
    }
    const auto p = (demoDir() / "bracket.stl").string();
    fruit::writeStl(p, m);
    return p;
}

// A tips coupon's load as the demo scorer judges it: a tile's from the replay
// (as the fit reads it), a disc's per tip.
double demoLoad(const nlohmann::json& p) {
    return p.contains("load_mm2") ? p["load_mm2"].get<double>() : p["load_per_tip_mm2"].get<double>();
}

// "@demo-profile": a resin profile from `fruitslicer fit`, fitted to a tips
// plate scored as a resin a little weaker than the borrowed values would be.
std::string demoProfile() {
    const fruit::CalibrationPlate plate =
        fruit::tipsPlate(fruit::TipsPlateOptions{}, fruit::PrinterProfile::saturn4Ultra16k());
    fruit::PlateResults res;
    res.kind = plate.kind;
    res.settings = plate.settings;
    for (const auto& c : plate.coupons) {
        fruit::CouponResult r;
        r.id = c.id;
        r.params = c.params;
        r.recorded = true;
        const double d = c.params["tip_diameter"].get<double>(), load = demoLoad(c.params);
        r.ok = load <= 0.8 * fruit::CapacityModel{}.capacity(d);
        r.scar = r.ok ? (d >= 0.6 ? 4 : d >= 0.4 ? 2 : 1) : 0;
        res.coupons.push_back(r);
    }
    fruit::FitOptions o;
    o.resin = "Demo resin";
    const auto p = (demoDir() / "demo resin.json").string();
    std::ofstream(p) << fruit::fitProfile({res}, o).dump(2) << "\n";
    return p;
}

// How the demo scorer finds a coupon: the tips hold up to 80 % of the
// borrowed capacity, and let go partly up to all of it; steep enough or
// close enough tips hold elsewhere.
App::Outcome demoOutcome(const std::string& kind, const nlohmann::json& p) {
    if (kind == "tips") {
        const double d = p["tip_diameter"].get<double>(), load = demoLoad(p);
        const double cap = fruit::CapacityModel{}.capacity(d);
        return load <= 0.8 * cap ? App::Outcome::Held : load <= cap ? App::Outcome::Partly : App::Outcome::FellOff;
    }
    if (kind == "spacing") {
        const double a = p["angle_deg"].get<double>();
        if (p["kind"] == "wedge") return a <= 45 ? App::Outcome::Held : a <= 55 ? App::Outcome::Partly : App::Outcome::FellOff;
        const double s = p["spacing_mm"].get<double>();
        return s <= 2 + a / 15 ? App::Outcome::Held : s <= 3 + a / 15 ? App::Outcome::Partly : App::Outcome::FellOff;
    }
    const double D = p["island_diameter"].get<double>(), k = p["tips"].get<double>();
    return D <= 1.7 * k ? App::Outcome::Held : App::Outcome::FellOff;
}

int demoMark(const nlohmann::json& p) {
    const double d = p.value("tip_diameter", 0.4);
    return d >= 0.6 ? 4 : d >= 0.4 ? 2 : 1;
}

// "@demo" for score_import: a sheet filled in by hand for `p`, as
// `fruitslicer calibrate` writes them (settings columns and all), with its
// manifest beside it. Every seventh coupon fell off.
std::string demoFilledSheet(const fruit::CalibrationPlate& p) {
    const std::string base = (demoDir() / ("by hand " + p.kind + ".stl")).string();
    std::ofstream(base + ".json") << p.manifest().dump(2) << "\n";
    std::istringstream in(p.csvTemplate());
    std::ostringstream out;
    std::string line;
    std::getline(in, line);
    out << line << "\n";
    for (int i = 1; std::getline(in, line); ++i) {
        line.resize(line.size() - 3);  // the empty result, scar and notes
        out << line << (i % 7 == 0 ? ",failed,,\"came off, film clean\"" : ",ok,2,") << "\n";
    }
    std::ofstream(base + ".results.csv") << out.str();
    return base + ".results.csv";
}

// "@demo-sample": a print file like one SatelLite saves, with 0.03 mm
// layers and its own exposures, for the Print step's settings.
std::string demoSample() {
    const auto p = (demoDir() / "sample 0.03 mm.goo").string();
    fruit::GooPrintRequest r;
    r.layer_height = 0.03;
    r.exposure = 1.5;
    r.bottom_exposure = 27.5;
    r.bottom_layers = 6;
    r.transition_layers = 6;
    const fruit::GooPrintSetup setup = fruit::buildGooSetup(fruit::PrinterProfile::saturn4Ultra16k(), r);
    fruit::GooExportOptions o;
    o.file_time = "2026-11-05 15:43:00";  // the same every run
    fruit::exportGoo(fruit::makeBox({-2, -2, 0}, {2, 2, 0.3}), setup.header, setup.grid, o, p);
    return p;
}

// "@demo-sample-2": the same box as "@demo-sample", with other exposures
// (2 s, bottom 30 s), for comparing two files.
std::string demoSample2() {
    const auto p = (demoDir() / "sample 2 s.goo").string();
    fruit::GooPrintRequest r;
    r.layer_height = 0.03;
    r.exposure = 2.0;
    r.bottom_exposure = 30;
    r.bottom_layers = 6;
    r.transition_layers = 6;
    const fruit::GooPrintSetup setup = fruit::buildGooSetup(fruit::PrinterProfile::saturn4Ultra16k(), r);
    fruit::GooExportOptions o;
    o.file_time = "2026-11-05 15:43:00";  // the same every run
    fruit::exportGoo(fruit::makeBox({-2, -2, 0}, {2, 2, 0.3}), setup.header, setup.grid, o, p);
    return p;
}

Step stepFrom(const std::string& s) {
    static const char* names[] = {"model", "orient", "supports", "layers", "print"};
    for (int i = 0; i < 5; ++i)
        if (s == names[i]) return static_cast<Step>(i);
    throw std::runtime_error("unknown step " + s);
}

Tool toolFrom(const std::string& s) {
    if (s == "mirror") return Tool::Mirror;
    if (s == "measure") return Tool::Measure;
    if (s == "duplicate") return Tool::Duplicate;
    if (s == "arrange") return Tool::Arrange;
    if (s == "merge") return Tool::Merge;
    if (s == "split") return Tool::Split;
    if (s == "label") return Tool::Label;
    if (s == "combine") return Tool::Combine;
    if (s == "cut") return Tool::Cut;
    static const char* names[] = {"none", "on_plate", "move", "rotate", "scale", "supports", "hollow", "repair"};
    for (int i = 0; i < 8; ++i)
        if (s == names[i]) return static_cast<Tool>(i);
    throw std::runtime_error("unknown tool " + s);
}

Side sideFrom(const std::string& s) {
    static const char* names[] = {"front", "back", "left", "right", "top", "bottom"};
    for (int i = 0; i < 6; ++i)
        if (s == names[i]) return static_cast<Side>(i);
    throw std::runtime_error("unknown side " + s);
}

SizeChoice sizeFrom(const std::string& s) {
    if (s == "full") return SizeChoice::Full;
    if (s == "largest") return SizeChoice::Largest;
    if (s == "custom") return SizeChoice::Custom;
    if (s == "inches") return SizeChoice::Inches;
    throw std::runtime_error("unknown size choice " + s);
}

ViewPreset viewFrom(const std::string& s) {
    if (s == "front") return ViewPreset::Front;
    if (s == "side") return ViewPreset::Side;
    if (s == "below") return ViewPreset::Below;
    if (s == "angled") return ViewPreset::Angled;
    throw std::runtime_error("unknown view " + s);
}

Screen screenFrom(const std::string& s) {
    if (s == "home") return Screen::Home;
    if (s == "job" || s == "model") return Screen::Job;
    if (s == "about") return Screen::About;
    if (s == "calibrate") return Screen::Calibrate;
    if (s == "orientation_check") return Screen::OrientationCheck;
    if (s == "printer") return Screen::Printer;
    if (s == "settings") return Screen::Settings;
    if (s == "setup") return Screen::Setup;
    if (s == "resins") return Screen::Resins;
    throw std::runtime_error("unknown screen " + s);
}

}  // namespace

int Script::run(App& app, const std::string& shot_dir, const std::function<std::vector<uint8_t>()>& render) {
    if (!shot_dir.empty()) std::filesystem::create_directories(shot_dir);
    const int pw = static_cast<int>(width_ * scale_), ph = static_cast<int>(height_ * scale_);
    for (const auto& step : steps_) {
        log::info("script: " + step.dump());
        // One `if` per kind of step, each ending in `continue`: not one long
        // else-if chain, which nests too deeply for Microsoft's compiler.
        if (step.contains("screen")) {
            app.setScreen(screenFrom(step["screen"].get<std::string>()));
            continue;
        }
        if (step.contains("open")) {
            std::string p = step["open"].get<std::string>();
            if (p == "@demo-job") p = (demoDir() / "bracket.fruitjob").string();
            else if (!p.empty() && p[0] == '@') p = demoPath(p);
            app.openPath(p);
            continue;
        }
        if (step.contains("add_part")) {
            // Another model onto the plate (then the health dialog, as for open).
            std::string p = step["add_part"].get<std::string>();
            if (!p.empty() && p[0] == '@') p = demoPath(p);
            app.addPartFrom(p);
            continue;
        }
        if (step.contains("select_part") || step.contains("remove_part")) {
            const bool select = step.contains("select_part");
            const int i = step[select ? "select_part" : "remove_part"].get<int>() - 1;  // 1 = the first
            const auto& doc = app.document();
            if (!doc || i < 0 || i >= static_cast<int>(doc->partCount()))
                throw std::runtime_error("select_part/remove_part: no such part");
            const int id = doc->parts()[static_cast<std::size_t>(i)].id();
            if (select) app.selectPart(id);
            else app.removePart(id);
            continue;
        }
        if (step.contains("select_at")) {
            // [x, y, z, dx, dy, dz]: a click in the 3D view along that ray (printer coordinates) selects the part it meets.
            const auto& a = step["select_at"];
            const int id = app.pickPart({a[0].get<double>(), a[1].get<double>(), a[2].get<double>()},
                                        {a[3].get<double>(), a[4].get<double>(), a[5].get<double>()});
            if (id < 0) throw std::runtime_error("select_at: meets no part");
            app.selectPart(id);
            continue;
        }
        if (step.contains("save_job")) {
            std::string p = step["save_job"].get<std::string>();
            if (p == "@demo") p = (demoDir() / "bracket.fruitjob").string();
            app.saveJobTo(p);
            continue;
        }
        if (step.contains("unsaved")) {
            const std::string a = step["unsaved"].get<std::string>();
            app.answerUnsaved(a == "save"      ? App::UnsavedAnswer::Save
                              : a == "discard" ? App::UnsavedAnswer::DontSave
                                               : App::UnsavedAnswer::Cancel);
            continue;
        }
        if (step.contains("relink")) {
            const std::string a = step["relink"].get<std::string>();
            if (a == "copy") app.relinkOpen();
            else if (a == "cancel") app.relinkCancel();
            else app.relinkTo(a == "@demo" ? demoPath("@demo") : a);
            continue;
        }
        if (step.contains("remove")) {
            // Test set-up: "@demo" removes the demo bracket's STL (to make a saved job's model go missing).
            std::string p = step["remove"].get<std::string>();
            if (p == "@demo") p = (demoDir() / "bracket.stl").string();
            std::error_code ec;
            std::filesystem::remove(p, ec);
            continue;
        }
        if (step.contains("health")) {
            const std::string what = step["health"].get<std::string>();
            if (what == "place") app.placeChecked();
            else if (what == "cancel") app.cancelChecked();
            else app.chooseSize(sizeFrom(what), step.value("percent", 0.0));
            continue;
        }
        if (step.contains("scale")) {
            app.setScalePercent(step["scale"].get<double>());
            continue;
        }
        if (step.contains("rotate")) {
            const auto& r = step["rotate"];
            app.setRotation({r[0].get<double>(), r[1].get<double>(), r[2].get<double>()});
            continue;
        }
        if (step.contains("lay_face")) {
            // The n-th largest flat face (1-based) of the selected part laid on the plate.
            const int n = step["lay_face"].get<int>();
            if (!app.layFace(n - 1)) throw std::runtime_error("lay_face: no flat face " + std::to_string(n) + " to lay down");
            continue;
        }
        if (step.contains("hover_face")) {
            app.setHoverFace(step["hover_face"].get<int>() - 1);  // lit as if the mouse were on it; 0 puts it out
            continue;
        }
        if (step.contains("cube_hover")) {
            // {"cube_hover": [x, y]}: the view cube drawn as if the pointer were at that point of it
            // (pixels from its centre, y down); {"cube_hover": false} takes the stand-in away.
            const auto& v = step["cube_hover"];
            if (v.is_array()) app.setCubeHover(std::pair<float, float>{v[0].get<float>(), v[1].get<float>()});
            else app.setCubeHover(std::nullopt);
            continue;
        }
        if (step.contains("cube_click")) {
            // {"cube_click": [x, y]}: a click on that point of the view cube.
            app.clickViewCube(step["cube_click"][0].get<float>(), step["cube_click"][1].get<float>());
            continue;
        }
        if (step.contains("cube_drag")) {
            // {"cube_drag": [dx, dy]}: the view cube dragged by so many pixels.
            app.dragViewCube(step["cube_drag"][0].get<float>(), step["cube_drag"][1].get<float>());
            continue;
        }
        if (step.contains("hover_point")) {
            // {"hover_point": [x, y, z]}: the selected part's surface nearest that point (printer mm) lit as
            // if the mouse were on it; {"hover_point": false} puts it out.
            const auto& v = step["hover_point"];
            if (v.is_array()) app.setHoverPoint(fruit::Vec3{v[0].get<double>(), v[1].get<double>(), v[2].get<double>()});
            else app.setHoverPoint(std::nullopt);
            continue;
        }
        if (step.contains("lay_point")) {
            // {"lay_point": [x, y, z]}: On plate's click on the selected part's surface nearest that point.
            const auto& v = step["lay_point"];
            const SurfacePick s = app.surfaceNear({v[0].get<double>(), v[1].get<double>(), v[2].get<double>()});
            if (s.kind == SurfacePick::Kind::None) throw std::runtime_error("lay_point: no surface of the selected part there");
            app.laySurface(s);
            continue;
        }
        if (step.contains("sits")) {
            app.setOnPlate(step["sits"].get<std::string>() == "flat");
            continue;
        }
        if (step.contains("fit")) {
            app.scaleToFit();
            continue;
        }
        if (step.contains("move")) {
            const auto& m = step["move"];
            app.setPosition({m[0].get<double>(), m[1].get<double>()});
            continue;
        }
        if (step.contains("nudge")) {
            const auto& m = step["nudge"];
            app.nudge(m[0].get<double>(), m[1].get<double>());
            continue;
        }
        if (step.contains("centre")) {
            app.centreModel();
            continue;
        }
        if (step.contains("turn")) {
            app.turnQuarter();
            continue;
        }
        if (step.contains("slide_on")) {
            app.slideOntoPlate();
            continue;
        }
        if (step.contains("drag")) {
            // ["move_x" | "move_y" | "turn_x" | "turn_y" | "turn_z", amount (mm or degrees), snap (⇧)]
            const auto& d = step["drag"];
            const std::string h = d[0].get<std::string>();
            const Handle handle = h == "move_x"   ? Handle::MoveX
                                  : h == "move_y" ? Handle::MoveY
                                  : h == "turn_x" ? Handle::TurnX
                                  : h == "turn_y" ? Handle::TurnY
                                  : h == "turn_z" ? Handle::TurnZ
                                                  : Handle::None;
            if (handle == Handle::None) throw std::runtime_error("unknown handle " + h);
            app.dragHandleBy(handle, d[1].get<double>(), d.size() > 2 && d[2].get<bool>());
            continue;
        }
        if (step.contains("undo")) {
            for (int i = 0, n = step["undo"].get<int>(); i < n; ++i) app.undo();
            continue;
        }
        if (step.contains("redo")) {
            for (int i = 0, n = step["redo"].get<int>(); i < n; ++i) app.redo();
            continue;
        }
        if (step.contains("step")) {
            app.goToStep(stepFrom(step["step"].get<std::string>()));
            continue;
        }
        if (step.contains("tool")) {
            app.openTool(toolFrom(step["tool"].get<std::string>()));
            continue;
        }
        if (step.contains("mirror")) {
            const std::string a = step["mirror"].get<std::string>();
            if (a != "x" && a != "y" && a != "z") throw std::runtime_error("unknown mirror axis " + a);
            app.mirrorModel(a == "x" ? 0 : a == "y" ? 1 : 2);
            continue;
        }
        if (step.contains("part_menu") || step.contains("part_menu_duplicate")) {
            // {"part_menu": n} opens part n's menu (1-based) where a double-click on its row would, at
            // "at": [x, y] (default beside the Job panel's Parts list at 1440 x 900);
            // {"part_menu_duplicate": n} is that menu's Duplicate.
            const bool dup = step.contains("part_menu_duplicate");
            const int n = (dup ? step["part_menu_duplicate"] : step["part_menu"]).get<int>();
            if (!app.document() || n < 1 || n > static_cast<int>(app.document()->partCount()))
                throw std::runtime_error("no part " + std::to_string(n));
            const int id = app.document()->parts()[static_cast<std::size_t>(n - 1)].id();
            if (dup) app.duplicateOnce(id);
            else if (step.contains("at")) app.openPartMenu(id, step["at"][0].get<float>(), step["at"][1].get<float>());
            else app.openPartMenu(id, 850, 236);
            continue;
        }
        if (step.contains("duplicate")) {
            app.partsTools().copies = std::clamp(step["duplicate"].get<int>(), 1, kMaxCopies);
            app.duplicateParts();
            continue;
        }
        if (step.contains("layouts")) {
            // "find": Arrange's Find layouts (then {"wait": "jobs"}); "close": back to the job.
            const std::string a = step["layouts"].get<std::string>();
            if (a == "find") app.findLayouts();
            else if (a == "close") app.closeLayouts();
            else throw std::runtime_error("unknown layouts step " + a);
            continue;
        }
        if (step.contains("layout_use")) {
            app.useLayout(step["layout_use"].get<int>() - 1);  // 1 = the first
            continue;
        }
        if (step.contains("arrange_turn")) {
            app.partsTools().arrange_turn = step["arrange_turn"].get<bool>();
            continue;
        }
        if (step.contains("arrange")) {
            if (step["arrange"].is_number()) app.partsTools().arrange_gap = step["arrange"].get<double>();
            app.arrangeAll();
            continue;
        }
        if (step.contains("split")) {
            app.splitSelected();
            continue;
        }
        if (step.contains("merge_parts")) {
            // {"merge_parts": "join" | "fuse"}; {"merge_pick": [n, ...]} (1-based) first leaves the others out
            const std::string how = step["merge_parts"].get<std::string>();
            if (how != "join" && how != "fuse") throw std::runtime_error("unknown merge " + how);
            app.mergeParts(how == "fuse");
            continue;
        }
        if (step.contains("merge_pick")) {
            if (!app.document()) throw std::runtime_error("merge_pick: no job");
            std::vector<int> on;
            for (const auto& n : step["merge_pick"]) {
                const int i = n.get<int>() - 1;
                if (i < 0 || i >= static_cast<int>(app.document()->partCount())) throw std::runtime_error("merge_pick: no such part");
                on.push_back(app.document()->parts()[static_cast<std::size_t>(i)].id());
            }
            for (const Part& p : app.document()->parts())
                app.mergePick(p.id(), std::find(on.begin(), on.end(), p.id()) != on.end());
            continue;
        }
        if (step.contains("collisions")) {
            // {"collisions": "wait"} lets the background check finish; {"collisions": mm} sets the least gap
            if (step["collisions"].is_number()) app.collisionGap() = step["collisions"].get<double>();
            else app.finishCollisions();
            continue;
        }
        if (step.contains("measure")) {
            // Points on the plate; each is brought onto the surface along the line to the middle of the
            // part whose middle is nearest it (with one part, the model's middle).
            if (step["measure"].is_string()) {
                app.clearMeasure();
            } else if (app.document()) {
                for (const auto& q : step["measure"]) {
                    const fruit::Vec3 from{q[0].get<double>(), q[1].get<double>(), q[2].get<double>()};
                    fruit::Vec3 mid = app.document()->placedBox().center();
                    double best = -1;
                    for (const Part& part : app.document()->parts()) {
                        const fruit::Vec3 c = part.box().center(), d = c - from;
                        const double dd = d.x * d.x + d.y * d.y + d.z * d.z;
                        if (app.document()->partCount() > 1 && (best < 0 || dd < best)) best = dd, mid = c;
                    }
                    fruit::Vec3 at, n;
                    if (!app.pickModel(from, mid - from, &at, &n)) throw std::runtime_error("measure: no model there");
                    app.measureClick(at);
                }
            }
            continue;
        }
        if (step.contains("close_tool")) {
            app.closeToolPanel();
            continue;
        }
        if (step.contains("job_tab")) {
            const std::string tab = step["job_tab"].get<std::string>();
            app.jobTab() = tab == "collisions" ? 2 : tab == "hollows" ? 1 : 0;
            continue;
        }
        if (step.contains("side")) {
            app.toggleSide(sideFrom(step["side"].get<std::string>()));
            continue;
        }
        if (step.contains("orient")) {
            const std::string what = step["orient"].get<std::string>();
            if (what == "find") app.findOrientation();
            else if (what == "settings") app.showOrientSettings();
            else throw std::runtime_error("unknown orient step " + what);
            continue;
        }
        if (step.contains("hollow")) {
            const std::string what = step["hollow"].get<std::string>();
            if (what == "open") app.showHollow();
            else if (what == "apply") app.applyHollow();
            else throw std::runtime_error("unknown hollow step " + what);
            continue;
        }
        if (step.contains("hollow_fix") || step.contains("hollow_it") || step.contains("hole_place") ||
            step.contains("hole_diameter")) {
            const auto& doc = app.document();
            if (!doc) throw std::runtime_error("hollow choices: no model open");
            HollowChoices c = doc->hollow.choices;
            if (step.contains("hollow_fix")) {
                const std::string f = step["hollow_fix"].get<std::string>();
                c.hollow = false;
                c.fix = f == "fill" ? HollowChoices::Fix::Fill
                        : f == "leave" ? HollowChoices::Fix::Leave
                                       : HollowChoices::Fix::Holes;
            }
            if (step.contains("hollow_it")) c.hollow = step["hollow_it"].get<bool>();
            c.wall = step.value("wall", c.wall);
            c.ceiling_lean = step.value("lean", c.ceiling_lean);
            if (step.contains("hole_place")) c.auto_holes = step["hole_place"].get<std::string>() != "hand";
            c.hole_diameter = step.value("hole_diameter", c.hole_diameter);
            app.setHollowChoices(c);
            continue;
        }
        if (step.contains("hole_ray")) {
            // [x, y, z, dx, dy, dz]: from (x, y, z) mm off the middle of the placed model, along (dx, dy, dz);
            // a hole goes in where that first meets the model, as a click there would put it.
            const auto& a = step["hole_ray"];
            const auto& doc = app.document();
            if (!doc) throw std::runtime_error("hole_ray: no model open");
            const fruit::BBox3 b = doc->part().box();  // the selected part's
            const fruit::Vec3 mid = (b.min + b.max) * 0.5;
            fruit::Vec3 pos, n;
            if (!app.pickModel({mid.x + a[0].get<double>(), mid.y + a[1].get<double>(), mid.z + a[2].get<double>()},
                               fruit::normalized({a[3].get<double>(), a[4].get<double>(), a[5].get<double>()}), &pos, &n))
                throw std::runtime_error("hole_ray: misses the model");
            app.addHoleAt(pos, n);
            continue;
        }
        if (step.contains("cut")) {
            app.setCutAway(step["cut"].get<bool>());
            continue;
        }
        if (step.contains("cut_axis")) {
            // The Hollow screen's cut: "x", "y" or "height", as its buttons set it.
            const std::string a = step["cut_axis"].get<std::string>();
            if (a != "x" && a != "y" && a != "height") throw std::runtime_error("cut_axis: x, y or height");
            app.setHollowCutAxis(a == "x" ? 0 : a == "y" ? 1 : 2);
            continue;
        }
        if (step.contains("cut_at")) {
            // Where along its axis, mm off the middle of the job (as its slider sets it).
            App::HollowCut c = app.hollowCut();
            const auto [lo, hi] = app.hollowCutRange(c.axis);
            c.at = (lo + hi) / 2 + step["cut_at"].get<double>();
            app.setHollowCut(c);
            continue;
        }
        if (step.contains("cut_flip")) {
            App::HollowCut c = app.hollowCut();
            c.keep_above = !c.keep_above;
            app.setHollowCut(c);
            continue;
        }
        if (step.contains("hole_remove")) {
            app.removeHole(step["hole_remove"].get<int>() - 1);  // 1 = the first
            continue;
        }
        if (step.contains("hollow_accept")) {
            // 1 = the Hollow screen's first hollow; negative takes it back.
            const int i = step["hollow_accept"].get<int>();
            if (i == 0) throw std::runtime_error("hollow_accept: 1 is the first hollow, -1 takes it back");
            if (!app.acceptHollow(static_cast<std::size_t>(std::abs(i) - 1), i > 0))
                throw std::runtime_error("hollow_accept: no such hollow, or the hollows aren't found yet");
            continue;
        }
        if (step.contains("hollow_select")) {
            // 1 = the Hollow screen's first hollow, chosen and the view turned to it; 0 chooses none.
            app.selectHollow(step["hollow_select"].get<int>() - 1);
            continue;
        }
        if (step.contains("hollow_vent")) {
            // 1 = a vent into the first hollow, where the screen suggests one; negative takes its vents out.
            const int i = step["hollow_vent"].get<int>();
            if (i == 0) throw std::runtime_error("hollow_vent: 1 is the first hollow, -1 takes its vents out");
            if (i > 0 && !app.addVent(static_cast<std::size_t>(i - 1)))
                throw std::runtime_error("hollow_vent: no vent fits that hollow, or the hollows aren't found yet");
            if (i < 0) app.removeVents(static_cast<std::size_t>(-i - 1));
            continue;
        }
        if (step.contains("hollow_tilt")) {
            // {"hollow_tilt": 1}: find a tilt for the first hollow's part; {"hollow_tilt": "use"}: turn it as found.
            if (step["hollow_tilt"].is_string()) {
                const auto& doc = app.document();
                if (!doc || !doc->hollow.tilt || doc->hollow.tilt->pick < 0)
                    throw std::runtime_error("hollow_tilt: no tilt found to use");
                app.useCupTilt(doc->hollow.tilt->tries[static_cast<std::size_t>(doc->hollow.tilt->pick)]);
            } else {
                app.findCupTilt(static_cast<std::size_t>(step["hollow_tilt"].get<int>() - 1));
            }
            continue;
        }
        if (step.contains("use")) {
            app.useOrientation(step["use"].get<int>() - 1);  // 1 = option 1; 0 keeps how it sits
            continue;
        }
        if (step.contains("supports")) {
            const std::string what = step["supports"].get<std::string>();
            if (what == "now") {
                app.supportsNow();  // the accent button from any place
            } else {
                if (what != "generate") throw std::runtime_error("unknown supports step " + what);
                app.generateSupports();
            }
            continue;
        }
        if (step.contains("quick")) {
            // {"quick": {"how_many": 1-5, "tip": 0.3 | 0.4 | 0.6, "look_further": bool}}: the quick support controls
            if (!app.document()) throw std::runtime_error("quick: no model open");
            SupportChoices c = app.supportChoicesShown();  // All parts', or the selected part's
            const auto& q = step["quick"];
            if (q.contains("how_many")) c.how_many = std::clamp(q["how_many"].get<int>(), 1, kQuickStops);
            if (q.contains("tip")) {
                const double mm = q["tip"].get<double>();
                c.usual_tip = mm < 0.35 ? 1 : mm < 0.5 ? 2 : 3;
            }
            if (q.contains("look_further")) c.look_further = q["look_further"].get<bool>();
            app.setSupportChoices(c);
            continue;
        }
        if (step.contains("scroll_panel")) {
            app.scrollToolPanel(step["scroll_panel"].get<std::string>() == "end");
            continue;
        }
        if (step.contains("quick_reset")) {
            app.resetQuickSupport();
            continue;
        }
        if (step.contains("raft")) {
            app.setOnPlate(!step["raft"].get<bool>());
            continue;
        }
        if (step.contains("raft_type")) {
            // {"raft_type": "pads" | "full"}: the raft's kind, with the supports made stale like any setting
            SupportChoices c = app.supportChoicesShown();
            const bool full = step["raft_type"].get<std::string>() == "full";
            c.raft = full ? fruit::plainBaseSpec() : fruit::leastResinSpec();
            c.raft_preset.name = full ? "Plain base" : fruit::kDefaultRaftPreset;
            app.setSupportChoices(c);
            continue;
        }
        if (step.contains("height_correction")) {
            app.setHeightCorrection(step["height_correction"].get<double>());
            continue;
        }
        if (step.contains("lift_custom")) {
            app.liftCustomOpen() = step["lift_custom"].get<bool>();  // the Lift row's Custom… field
            continue;
        }
        if (step.contains("lift")) {
            app.setLift(step["lift"].get<double>());
            continue;
        }
        if (step.contains("lift_slide")) {
            render();  // the panel drawn, so where its slider is is known
            const App::SliderTrack t = app.liftTrack();
            if (t.hi <= t.lo) throw std::runtime_error("lift_slide: the Lift height slider is not shown");
            const int from = step["lift_slide"][0].get<int>(), to = step["lift_slide"][1].get<int>();
            if (std::min(from, to) < t.lo || std::max(from, to) > t.hi)
                throw std::runtime_error("lift_slide: no such stop");
            const auto at = [&](int stop) {
                return t.x0 + (t.x1 - t.x0) * static_cast<float>(stop - t.lo) / static_cast<float>(t.hi - t.lo);
            };
            const auto frames = [&](int n) {
                for (int i = 0; i < n; ++i) render();
            };
            pointer_ = Pointer{at(from), t.y, false};
            frames(2);
            pointer_->down = true;
            frames(3);
            for (int s = from; s != to; s += to > from ? 1 : -1) {
                pointer_->x = at(s + (to > from ? 1 : -1));
                frames(3);
            }
            pointer_->down = false;
            frames(3);
            pointer_.reset();
            frames(2);
            continue;
        }
        if (step.contains("click_part") || step.contains("click_empty")) {
            // A click with the mouse in the 3D view: {"click_part": n} on the middle of part n (1-based),
            // {"click_empty": true} on the plate where no part is.
            render();  // the view drawn, so where it is is known
            const App::ViewRect r = app.viewRect();
            const auto& doc = app.document();
            if (!doc || r.w <= 0 || r.h <= 0) throw std::runtime_error("click: no job in view");
            const M4 vp = app.camera().proj(r.w / r.h) * app.camera().view();
            const auto project = [&](const fruit::Vec3& w, float* x, float* y) {
                const float* m = vp.m;
                const float px = m[0] * w.x + m[4] * w.y + m[8] * w.z + m[12];
                const float py = m[1] * w.x + m[5] * w.y + m[9] * w.z + m[13];
                const float pw = m[3] * w.x + m[7] * w.y + m[11] * w.z + m[15];
                if (pw <= 1e-4f) return false;
                *x = r.x + (px / pw * 0.5f + 0.5f) * r.w;
                *y = r.y + (0.5f - py / pw * 0.5f) * r.h;
                return true;
            };
            const auto partAt = [&](float x, float y) {
                const float nx = 2 * (x - r.x) / r.w - 1, ny = 1 - 2 * (y - r.y) / r.h;
                V3 o, d;
                app.camera().ray(nx, ny, r.w / r.h, &o, &d);
                return app.pickPart({o.x, o.y, o.z}, {d.x, d.y, d.z});
            };
            float x = 0, y = 0;
            if (step.contains("click_part")) {
                const int n = step["click_part"].get<int>();
                if (n < 1 || n > static_cast<int>(doc->partCount())) throw std::runtime_error("click_part: no part " + std::to_string(n));
                const Part& part = doc->parts()[static_cast<std::size_t>(n - 1)];
                // The point well inside the part (it and the points 3 pixels round it on the part),
                // nearest its outline's middle on screen (that middle may be air). Whole pixels, as
                // the mouse is.
                float cx = 0, cy = 0;
                if (!project(part.box().center(), &cx, &cy))
                    throw std::runtime_error("click_part: part " + std::to_string(n) + " is not in view");
                cx = std::floor(cx), cy = std::floor(cy);
                const auto inside = [&](float px, float py) {
                    for (const auto& o : {std::array<float, 2>{0, 0}, {3, 0}, {-3, 0}, {0, 3}, {0, -3}})
                        if (partAt(px + o[0], py + o[1]) != part.id()) return false;
                    return true;
                };
                float best = 1e9f;
                for (int dy = -80; dy <= 80; dy += 4)
                    for (int dx = -80; dx <= 80; dx += 4) {
                        const float d = static_cast<float>(dx * dx + dy * dy);
                        if (d < best && inside(cx + dx, cy + dy)) {
                            best = d;
                            x = cx + dx, y = cy + dy;
                        }
                    }
                if (best > 1e8f) throw std::runtime_error("click_part: part " + std::to_string(n) + " is not under its middle");
            } else {
                // A place in the view clear of the panels and buttons floating on it, with no part and no
                // handle under it.
                const float q[5][2] = {{0.85f, 0.32f}, {0.62f, 0.2f}, {0.85f, 0.62f}, {0.45f, 0.2f}, {0.72f, 0.75f}};
                bool found = false;
                for (const auto& c : q) {
                    x = std::floor(r.x + c[0] * r.w), y = std::floor(r.y + c[1] * r.h);
                    if (partAt(x, y) >= 0) continue;
                    pointer_ = Pointer{x, y, false};
                    render();
                    render();
                    // Over the view itself, not a panel or button floating on it.
                    const ImGuiWindow* over = ImGui::GetCurrentContext()->HoveredWindow;
                    const bool clear = app.hoverHandle() == Handle::None && over &&
                                       std::string(over->Name).find("viewport") != std::string::npos &&
                                       !ImGui::IsAnyItemHovered();
                    pointer_.reset();
                    if (clear) {
                        found = true;
                        break;
                    }
                }
                if (!found) throw std::runtime_error("click_empty: no empty place in view");
            }
            const auto frames = [&](int k) {
                for (int i = 0; i < k; ++i) render();
            };
            pointer_ = Pointer{x, y, false};
            frames(2);
            pointer_->down = true;
            frames(2);
            pointer_->down = false;
            frames(2);
            pointer_.reset();
            frames(1);
            continue;
        }
        if (step.contains("handles_shown")) {
            // {"handles_shown": bool}: fails the script unless the handles that place a part are (not) shown.
            const bool want = step["handles_shown"].get<bool>();
            if (app.handlesShown() != want)
                throw std::runtime_error(std::string("handles_shown: they are ") + (want ? "not shown" : "shown"));
            continue;
        }
        if (step.contains("lift_is")) {
            const double want = step["lift_is"].get<double>();
            const auto& doc = app.document();
            if (!doc) throw std::runtime_error("lift_is: no job open");
            const double got = doc->placement().elevation;
            if (std::abs(got - want) > 1e-6)
                throw std::runtime_error(strf("lift_is: the lift is %g mm, not %g mm", got, want));
            continue;
        }
        if (step.contains("tip_size") || step.contains("spacing") || step.contains("merge")) {
            SupportChoices c = app.supportChoicesShown();
            if (step.contains("tip_size")) {
                const double d = step["tip_size"].get<double>();
                c.usual_tip = d < 0.35 ? 1 : (d < 0.5 ? 2 : 3);
            }
            if (step.contains("spacing")) c.density = step["spacing"].get<double>();
            if (step.contains("merge")) c.merge = step["merge"].get<bool>();
            app.setSupportChoices(c);
            continue;
        }
        if (step.contains("supports_for")) {
            // {"supports_for": "all" | "part"}: the Supports panel's switch (part: the selected one).
            const std::string what = step["supports_for"].get<std::string>();
            if (what != "all" && what != "part") throw std::runtime_error("supports_for: all or part");
            app.setSupportsForPart(what == "part");
            continue;
        }
        if (step.contains("supports_section")) {
            // {"supports_section": {"tips": false, "raft": true, "rafts": true}}: the panel's sections folded or open.
            for (const auto& [k, v] : step["supports_section"].items()) {
                const int which = k == "tips" ? kSectionTips : k == "raft" ? kSectionRaft : k == "rafts" ? kSectionRafts : -1;
                if (which < 0) throw std::runtime_error("supports_section: tips, raft or rafts");
                app.setSupportsSectionOpen(which, v.get<bool>());
            }
            continue;
        }
        if (step.contains("share_raft") || step.contains("separate_raft") || step.contains("own_raft") ||
            step.contains("use_job_values")) {
            // {"share_raft": [2, 1]}: part 2's raft goes with part 1's; {"separate_raft": 1}: the parts on
            // part 1's raft each on their own; {"own_raft": 2}: part 2 alone on its own; {"use_job_values": 2}:
            // part 2 back to All parts' values. Parts are counted from 1.
            const auto& doc = app.document();
            if (!doc) throw std::runtime_error("rafts: no job open");
            const auto id = [&](const nlohmann::json& j) {
                const int i = j.get<int>() - 1;
                if (i < 0 || i >= static_cast<int>(doc->partCount())) throw std::runtime_error("rafts: no such part");
                return doc->parts()[static_cast<std::size_t>(i)].id();
            };
            if (step.contains("share_raft")) app.shareRaft(id(step["share_raft"][0]), id(step["share_raft"][1]));
            else if (step.contains("separate_raft")) app.separateRaft(id(step["separate_raft"]));
            else if (step.contains("own_raft")) app.leaveRaft(id(step["own_raft"]));
            else app.useJobValues(id(step["use_job_values"]));
            continue;
        }
        if (step.contains("rafts_are")) {
            // {"rafts_are": [[1, 2], [3]]}: the rafts (as made when the supports are up to date, else as
            // chosen), each with its parts counted from 1; parts on the plate are on none.
            const auto& doc = app.document();
            if (!doc) throw std::runtime_error("rafts_are: no job open");
            std::vector<std::vector<int>> got;
            const SupportState& st = doc->supports;
            std::vector<RaftGroup> rafts;
            if (st.result && st.fresh(doc->revision(), doc->supportSettings()))
                for (const auto& g : st.result->rafts) rafts.push_back(g);
            else
                rafts = chosenRafts(*doc, st.setup());
            for (const RaftGroup& g : rafts) {
                got.emplace_back();
                for (const int pid : g.parts) got.back().push_back(doc->partIndex(pid) + 1);
            }
            const auto want = step["rafts_are"].get<std::vector<std::vector<int>>>();
            if (got != want) throw std::runtime_error("rafts_are: the rafts are " + nlohmann::json(got).dump());
            continue;
        }
        if (step.contains("part_is")) {
            // {"part_is": {"part": 2, "lift": 6, "on_plate": false, "tip": 0.6, "how_many": 4}}: part 2's
            // values as the panel would show them for it (any of them).
            const auto& doc = app.document();
            if (!doc) throw std::runtime_error("part_is: no job open");
            const auto& w = step["part_is"];
            const int i = w.at("part").get<int>() - 1;
            if (i < 0 || i >= static_cast<int>(doc->partCount())) throw std::runtime_error("part_is: no such part");
            const Part& part = doc->parts()[static_cast<std::size_t>(i)];
            const SupportChoices c = doc->supports.setup().forPart(part.id());
            if (w.contains("lift") && std::abs(part.placement().elevation - w["lift"].get<double>()) > 1e-6)
                throw std::runtime_error(strf("part_is: its lift is %g mm", part.placement().elevation));
            if (w.contains("on_plate") && part.placement().on_plate != w["on_plate"].get<bool>())
                throw std::runtime_error(part.placement().on_plate ? "part_is: it is on the plate" : "part_is: it is on a raft");
            if (w.contains("tip")) {
                const double d = w["tip"].get<double>();
                if (c.usual_tip != (d < 0.35 ? 1 : (d < 0.5 ? 2 : 3))) throw std::runtime_error("part_is: its tip size differs");
            }
            if (w.contains("how_many") && c.how_many != w["how_many"].get<int>())
                throw std::runtime_error(strf("part_is: its How many is %d", c.how_many));
            continue;
        }
        if (step.contains("supports_view")) {
            const std::string v = step["supports_view"].get<std::string>();
            app.setSupportsView(v == "why"    ? SupportsView::Why
                                : v == "tips" ? SupportsView::TipsOnly
                                : v == "risk" ? SupportsView::Risk
                                              : SupportsView::Supports);
            continue;
        }
        if (step.contains("risk")) {
            // {"risk": "wait"} lets the replay of the print finish; {"risk": "show"} is "Show them on the model"
            const std::string what = step["risk"].get<std::string>();
            if (what == "show") app.showRisk();
            else app.finishRisk();
            continue;
        }
        if (step.contains("risk_place")) {
            app.selectRiskPlace(step["risk_place"].get<int>() - 1);  // 1-based, as numbered; 0: none
            continue;
        }
        if (step.contains("risk_layer")) {
            app.showRiskLayer(step["risk_layer"].get<int>() - 1);  // the place's "Go to layer"
            continue;
        }
        if (step.contains("layers_risk")) {
            app.setLayersRisk(step["layers_risk"].get<bool>());
            continue;
        }
        if (step.contains("risk_colour")) {
            const std::string by = step["risk_colour"].get<std::string>();
            if (by != "lost" && by != "breaks") throw std::runtime_error("risk_colour: lost or breaks, not " + by);
            app.setRiskHeatOf(by == "lost" ? HeatOf::Lost : HeatOf::Breaks);
            continue;
        }
        if (step.contains("select_tip")) {
            app.selectTip(step["select_tip"].get<int>());
            continue;
        }
        if (step.contains("layer")) {
            app.setLayer(step["layer"].get<int>() - 1);  // 1-based, as shown
            continue;
        }
        if (step.contains("show_below")) {
            app.setShowBelow(step["show_below"].get<bool>());
            continue;
        }
        if (step.contains("problems")) {
            app.showProblems(step["problems"].get<bool>());
            continue;
        }
        if (step.contains("advanced")) {
            const std::string what = step["advanced"].get<std::string>();
            if (what == "open") app.showAdvanced(true);
            else if (what == "close") app.showAdvanced(false);
            else if (what == "reset") app.resetAdvanced();
            else if (what == "apply") app.applyAdvanced();
            else throw std::runtime_error("unknown advanced step " + what);
            continue;
        }
        if (step.contains("slicing_page")) {
            // {"slicing_page": "open" | "used" | "close" | "slice" | "slice_now" | "layer_height" | "layer_height_close"}:
            // the Slicing settings page ("slice" is the Slice button; "used": as the Layers place opens it).
            const std::string what = step["slicing_page"].get<std::string>();
            if (what == "open") app.showSlicing(true);
            else if (what == "used") app.showSlicing(true, true);
            else if (what == "close") app.showSlicing(false);
            else if (what == "slice") app.slice();
            else if (what == "slice_now") app.sliceNow();
            else if (what == "layer_height") app.showLayerHeight(true);
            else if (what == "layer_height_close") app.showLayerHeight(false);
            else throw std::runtime_error("unknown slicing_page step " + what);
            continue;
        }
        if (step.contains("slicing_open_is")) {
            // {"slicing_open_is": true}: fails unless the Slicing settings page is (or isn't) showing.
            if (app.slicingOpen() != step["slicing_open_is"].get<bool>())
                throw std::runtime_error(std::string("slicing_open_is: the page is ") + (app.slicingOpen() ? "open" : "closed"));
            continue;
        }
        if (step.contains("settings_before_slice")) {
            app.setSettingsBeforeSlice(step["settings_before_slice"].get<bool>());
            continue;
        }
        if (step.contains("layer_height_pick")) {
            app.layerHeightPick() = step["layer_height_pick"].get<double>();  // a row on the Layer height page
            continue;
        }
        if (step.contains("layer_height_use")) {
            app.useLayerHeight(step["layer_height_use"].get<double>(), false);
            continue;
        }
        if (step.contains("layer_height_is")) {
            // {"layer_height_is": 0.05}: fails unless the print's layer height is that.
            if (!app.document()) throw std::runtime_error("layer_height_is: no job open");
            const double got = printLayerHeight(*app.document()), want = step["layer_height_is"].get<double>();
            if (std::abs(got - want) > 1e-6) throw std::runtime_error("layer_height_is: the print's is " + std::to_string(got));
            continue;
        }
        if (step.contains("tested_light")) {
            // {"tested_light": [0.05, 2.5, "published profile"]}: a tested time for the job's resin.
            const auto& t = step["tested_light"];
            if (!app.jobResin()) throw std::runtime_error("tested_light: the job's resin is not in the library");
            app.addTestedLight(t[0].get<double>(), t[1].get<double>(), t.size() > 2 ? t[2].get<std::string>() : std::string());
            continue;
        }
        if (step.contains("raft_page")) {
            // {"raft_page": "open" | "close" | "apply"}: the Raft page.
            const std::string what = step["raft_page"].get<std::string>();
            if (what == "open") app.showRaft(true);
            else if (what == "close") app.showRaft(false);
            else if (what == "apply") app.applyRaft();
            else throw std::runtime_error("unknown raft_page step " + what);
            continue;
        }
        if (step.contains("raft_preset")) {
            app.useRaftPreset(step["raft_preset"].get<std::string>());  // a built-in preset or one of yours
            continue;
        }
        if (step.contains("raft_value")) {
            // {"raft_value": {"reach": 2.5, ...}}: values changed on the Raft page (keys as in the job file).
            if (!app.document()) throw std::runtime_error("raft_value: no job open");
            nlohmann::json j = fruit::raftSpecToJson(app.document()->supports.choices.raft);
            for (const auto& [k, v] : step["raft_value"].items()) j[k] = v;
            app.editRaft(fruit::raftSpecFromJson(j));
            continue;
        }
        if (step.contains("raft_copy")) {
            app.askRaftCopy(step["raft_copy"].get<std::string>());  // Make a copy… on a preset's menu
            continue;
        }
        if (step.contains("raft_menu")) {
            app.openRaftMenu(step["raft_menu"].get<std::string>());  // a preset's ··· menu, for a picture
            continue;
        }
        if (step.contains("raft_new_jobs")) {
            app.setNewJobsRaft(step["raft_new_jobs"].get<std::string>());
            continue;
        }
        if (step.contains("raft_prompt_name")) {
            if (!app.raftPrompt()) throw std::runtime_error("raft_prompt_name: no name is being asked for");
            app.raftPrompt()->name = step["raft_prompt_name"].get<std::string>();
            continue;
        }
        if (step.contains("raft_prompt")) {
            // {"raft_prompt": "save" | "cancel"}: the name prompt's buttons.
            const std::string what = step["raft_prompt"].get<std::string>();
            if (what == "save") {
                if (!app.finishRaftPrompt()) throw std::runtime_error("raft_prompt: save refused: " + app.raftPromptProblem());
            } else if (what == "cancel") {
                app.cancelRaftPrompt();
            } else {
                throw std::runtime_error("unknown raft_prompt step " + what);
            }
            continue;
        }
        if (step.contains("raft_is")) {
            // {"raft_is": "name"}: fails unless the job's raft is that preset's (and has its values).
            const std::string want = step["raft_is"].get<std::string>();
            if (!app.document()) throw std::runtime_error("raft_is: no job open");
            const SupportChoices& c = app.document()->supports.choices;
            if (c.raft_preset.name != want) throw std::runtime_error("raft_is: the job's raft is " + c.raft_preset.name);
            const fruit::RaftSpec* s = presetSpec(want, app.raftPresets());
            if (!s || !(*s == c.raft)) throw std::runtime_error("raft_is: the job's raft has other values than " + want);
            continue;
        }
        if (step.contains("raft_prompt_is")) {
            // {"raft_prompt_is": "Copy of Easy release"}: the name the prompt offers ("" for no prompt).
            const std::string want = step["raft_prompt_is"].get<std::string>();
            const std::string got = app.raftPrompt() ? app.raftPrompt()->name : std::string();
            if (got != want) throw std::runtime_error("raft_prompt_is: the prompt offers \"" + got + "\"");
            continue;
        }
        if (step.contains("setting")) {
            const auto& kv = step["setting"];
            app.setAdvanced(kv[0].get<std::string>(), kv[1].get<double>());
            continue;
        }
        if (step.contains("exposures")) {
            const auto& e = step["exposures"];
            app.setExposures(e[0].get<double>(), e[1].get<double>());
            continue;
        }
        if (step.contains("start_setup")) {
            app.startSetup();
            continue;
        }
        if (step.contains("setup_step")) {
            app.setupStep() = step["setup_step"].get<int>();
            continue;
        }
        if (step.contains("default_sample")) {
            // Setup's print settings, from a file (refused if it is for another printer).
            std::string p = step["default_sample"].get<std::string>();
            if (p == "@demo-sample") p = demoSample();
            app.useDefaultSample(p);
            continue;
        }
        if (step.contains("typed_defaults")) {
            const auto& t = step["typed_defaults"];
            App::TypedDefaults& d = app.typedDefaults();
            d.exposure = t[0].get<double>();
            d.bottom_exposure = t[1].get<double>();
            d.bottom_layers = t[2].get<int>();
            d.transition_layers = t[3].get<int>();
            app.setupTyped() = true;
            continue;
        }
        if (step.contains("setup_typed")) {
            app.setupTyped() = step["setup_typed"].get<bool>();
            continue;
        }
        if (step.contains("resin_import")) {
            std::string p = step["resin_import"].get<std::string>();
            if (p == "@demo-profile") p = demoProfile();
            app.importResinFile(p);
            continue;
        }
        if (step.contains("resin_new_from")) {
            std::string p = step["resin_new_from"].get<std::string>();
            if (p == "@demo-sample") p = demoSample();
            app.newResinFromGooFile(p);
            continue;
        }
        if (step.contains("resin_select") || step.contains("job_resin") || step.contains("new_job_resin") ||
            step.contains("resin_delete")) {
            const char* key = step.contains("resin_select") ? "resin_select"
                              : step.contains("job_resin")   ? "job_resin"
                              : step.contains("resin_delete") ? "resin_delete"
                                                              : "new_job_resin";
            const std::string name = step[key].get<std::string>();
            std::string id;
            for (const Resin& r : app.resins())
                if (r.name == name) id = r.id;
            if (id.empty()) throw std::runtime_error("no resin called " + name);
            if (std::string(key) == "resin_select") app.resinSelected() = id;
            else if (std::string(key) == "job_resin") app.useResinForJob(id);
            else if (std::string(key) == "resin_delete") app.resinToDelete() = id;
            else app.setNewJobResin(id);
            continue;
        }
        if (step.contains("resin_print") || step.contains("resin_support")) {
            // The selected resin's own values, by field key: {"exposure": 1.8}.
            const bool print = step.contains("resin_print");
            const nlohmann::json& values = step[print ? "resin_print" : "resin_support"];
            for (auto it = values.begin(); it != values.end(); ++it) {
                if (print) app.setResinPrintValue(app.resinSelected(), it.key(), it.value().get<double>());
                else app.setResinSupportValue(app.resinSelected(), it.key(), it.value().get<double>());
            }
            continue;
        }
        if (step.contains("resin_print_reset")) {
            app.resetResinPrintRow(app.resinSelected(), step["resin_print_reset"].get<std::string>());
            continue;
        }
        if (step.contains("resin_support_reset")) {
            app.resetResinSupportRow(app.resinSelected(), step["resin_support_reset"].get<std::string>());
            continue;
        }
        if (step.contains("resin_delete_confirm")) {
            app.deleteResin(app.resinToDelete());
            continue;
        }
        if (step.contains("resin_menu")) {
            app.resinMenu() = step["resin_menu"].get<bool>();
            continue;
        }
        if (step.contains("plate")) {
            const std::string kind = step["plate"].get<std::string>();
            if (!isPlateKind(kind)) throw std::runtime_error("no plate called " + kind);
            app.openPlate(kind);
            app.plate();  // made here and now: the page shows it from the first frame, as a shot wants
            continue;
        }
        if (step.contains("plate_select")) {
            app.plateSelected() = step["plate_select"].get<int>();
            continue;
        }
        if (step.contains("plate_save_to")) {
            // "@demo": <kind>.goo in the demo folder, "@demo-stl": <kind>.stl, as the Save buttons would.
            std::string p = step["plate_save_to"].get<std::string>();
            if (p == "@demo") p = (demoDir() / (app.plateKind() + ".goo")).string();
            else if (p == "@demo-stl") p = (demoDir() / (app.plateKind() + ".stl")).string();
            app.savePlateTo(p);
            continue;
        }
        if (step.contains("score")) {
            const std::string kind = step["score"].get<std::string>();
            if (!isPlateKind(kind)) throw std::runtime_error("no plate called " + kind);
            app.openScores(kind);
            continue;
        }
        if (step.contains("score_select")) {
            app.scoreSelected() = step["score_select"].get<int>();
            continue;
        }
        if (step.contains("score_demo")) {
            // The first n coupons scored as by someone holding a resin a
            // little weaker than the borrowed values (as "@demo-profile").
            const int n = step["score_demo"].get<int>();
            if (!app.scores()) throw std::runtime_error("score_demo: no scores open");
            const std::vector<fruit::CouponResult> cs = app.scores()->coupons;
            for (int i = 0; i < n && i < static_cast<int>(cs.size()); ++i) {
                const auto& c = cs[static_cast<std::size_t>(i)];
                app.setScore(c.id, demoOutcome(app.plateKind(), c.params), demoMark(c.params), "");
                app.scoreSelected() = nextToScore(*app.scores(), c.id);  // as Save and go to the next coupon does
            }
            continue;
        }
        if (step.contains("fit_page")) {
            const std::string a = step["fit_page"].get<std::string>();
            if (a == "open") app.openFit();
            else if (a == "use") app.useFit();
            else throw std::runtime_error("unknown fit_page step " + a);
            continue;
        }
        if (step.contains("ab")) {
            if (step["ab"].get<std::string>() != "open") throw std::runtime_error("unknown ab step");
            app.openABSetup();
            continue;
        }
        if (step.contains("tools")) {
            const std::string t = step["tools"].get<std::string>();
            app.setScreen(Screen::Tools);
            app.toolsTab() = t == "compare" ? 1 : 0;
            continue;
        }
        if (step.contains("goo_inspect")) {
            std::string p = step["goo_inspect"].get<std::string>();
            if (p == "@demo-sample") p = demoSample();
            else if (p == "@demo-sample-2") p = demoSample2();
            app.inspectGooFile(p);
            continue;
        }
        if (step.contains("goo_check")) {
            app.checkGoo();
            continue;
        }
        if (step.contains("goo_compare")) {
            // [A, B]: "@demo-sample", "@demo-sample-2" (other exposures), or paths.
            for (int side = 0; side < 2; ++side) {
                std::string p = step["goo_compare"].at(static_cast<std::size_t>(side)).get<std::string>();
                if (p == "@demo-sample") p = demoSample();
                else if (p == "@demo-sample-2") p = demoSample2();
                app.setGooToCompare(side, p);
            }
            continue;
        }
        if (step.contains("ab_results")) {
            app.openABResults();
            continue;
        }
        if (step.contains("ab_select")) {
            app.abSelected() = step["ab_select"].get<int>();
            continue;
        }
        if (step.contains("ab_reveal")) {
            app.abRevealed() = step["ab_reveal"].get<bool>();
            continue;
        }
        if (step.contains("ab_score_demo")) {
            // The first n copies scored as by someone whose A copies (FruitSlicer's)
            // marked less and cleaned up faster; the last B copy only partly printed.
            const int n = step["ab_score_demo"].get<int>();
            const nlohmann::json m = app.abManifest();
            if (m.is_null()) throw std::runtime_error("ab_score_demo: no A/B test open");
            int i = 0, b_left = 0;
            for (const auto& c : m["copies"]) b_left += c["arm"] == "B" ? 1 : 0;
            for (const auto& c : m["copies"]) {
                if (i++ >= n) break;
                const int id = c["id"].get<int>();
                if (c["arm"] == "A") {
                    app.setABScore(id, App::Outcome::Held, 1 + id % 2, 40 + 3 * id, "");
                } else if (--b_left == 0) {
                    app.setABScore(id, App::Outcome::Partly, 4, 120, "one arm came off");
                } else {
                    app.setABScore(id, App::Outcome::Held, 3, 85 + 2 * id, "");
                }
            }
            continue;
        }
        if (step.contains("ab_copies")) {
            app.setABCopies(step["ab_copies"].get<int>());
            continue;
        }
        if (step.contains("ab_save_to")) {
            // "@demo": "<job> AB_A.stl" (and _B) in the demo folder, as the Save button would.
            std::string p = step["ab_save_to"].get<std::string>();
            if (p == "@demo" && app.document()) p = (demoDir() / (app.document()->name + " AB_A.stl")).string();
            app.saveABTo(p);
            continue;
        }
        if (step.contains("fit_table")) {
            app.fitTable() = step["fit_table"].get<bool>();
            continue;
        }
        if (step.contains("fit_save_to")) {
            // "@demo": the profile as "fitted profile.json" in the demo folder.
            std::string p = step["fit_save_to"].get<std::string>();
            if (p == "@demo") p = (demoDir() / "fitted profile.json").string();
            app.saveFitTo(p);
            continue;
        }
        if (step.contains("score_mirrored")) {
            app.scoreMirrored() = step["score_mirrored"].get<bool>();
            continue;
        }
        if (step.contains("score_import")) {
            std::string p = step["score_import"].get<std::string>();
            if (p == "@demo") p = demoFilledSheet(app.plate());
            app.importScoresFile(p);
            continue;
        }
        if (step.contains("licence")) {
            app.licenceOpen() = step["licence"].get<std::string>();
            continue;
        }
        if (step.contains("prefs")) {
            const auto& j = step["prefs"];
            Preferences q = app.preferences();
            q.smooth_view = j.value("smooth_view", q.smooth_view);
            q.cores = j.value("cores", q.cores);
            q.goo_to_drive = j.value("goo_to_drive", q.goo_to_drive);
            app.setPreferences(q);
            continue;
        }
        if (step.contains("sample")) {
            std::string p = step["sample"].get<std::string>();
            if (p == "@demo-sample") p = demoSample();
            app.useSample(p);
            continue;
        }
        if (step.contains("drive")) {
            platform::Volume v;
            const std::string d = step["drive"].get<std::string>();
            if (std::filesystem::path(d).is_absolute()) {
                // A drive mounted now, by where (a disk image, for a check on a
                // real FAT32 or exFAT file system), as the system lists it.
                bool found = false;
                for (const platform::Volume& m : platform::removableVolumes())
                    if (std::filesystem::path(m.path) == std::filesystem::path(d)) {
                        v = m;
                        found = true;
                    }
                if (!found) throw std::runtime_error("no USB drive is mounted at " + d);
            } else {
                // A stand-in USB drive: a folder under the demo directory, empty.
                if (d.empty() || d == "." || d == ".." || d.find_first_of("/\\") != std::string::npos)
                    throw std::runtime_error("a stand-in drive is named by one word, not " + d);
                v.name = d;
                v.path = (demoDir() / v.name).string();
                v.format = "MS-DOS (FAT32)";
                v.free_bytes = 15'500'000'000ULL;
                std::filesystem::remove_all(v.path);
                std::filesystem::create_directories(v.path);
            }
            app.drives().push_back(v);
            app.driveChoice() = static_cast<int>(app.drives().size()) - 1;
            continue;
        }
        if (step.contains("save")) {
            app.savePrint();  // first time: the orientation question
            continue;
        }
        if (step.contains("save_to")) {
            std::string p = step["save_to"].get<std::string>();
            if (p == "@demo" && app.document()) p = (demoDir() / (app.document()->name + ".goo")).string();
            app.savePrintTo(p, "");
            continue;
        }
        if (step.contains("orientation_piece")) {
            // "@demo": f.stl in the demo folder, as the Save f.stl… button would.
            std::string p = step["orientation_piece"].get<std::string>();
            if (p == "@demo") p = (demoDir() / "f.stl").string();
            app.saveOrientationPieceTo(p);
            continue;
        }
        if (step.contains("orientation_sample")) {
            // "@stand-in-flip-y" (or -flip-x, -as-is): a stand-in for SatelLite's slice of the F.
            std::string p = step["orientation_sample"].get<std::string>();
            if (p.rfind("@stand-in", 0) == 0) {
                const bool fx = p.find("flip-x") != std::string::npos, fy = p.find("flip-y") != std::string::npos;
                p = (demoDir() / "f_satellite.goo").string();
                writeStandInSatelliteF(p, fx, fy);
            }
            app.checkOrientationWith(p);
            continue;
        }
        if (step.contains("orientation_fix")) {
            app.useOrientationFix();
            continue;
        }
        if (step.contains("hinge")) {
            const std::string h = step["hinge"].get<std::string>();
            if (h == "none") app.setHinge(std::nullopt);
            else if (h == "back") app.setHinge(HingeChoice::Back);
            else if (h == "left") app.setHinge(HingeChoice::Left);
            else if (h == "right") app.setHinge(HingeChoice::Right);
            else if (h == "front") app.setHinge(HingeChoice::Front);
            else throw std::runtime_error("unknown hinge side " + h);
            continue;
        }
        if (step.contains("edit_tips")) {
            app.editTips(step["edit_tips"].get<bool>());
            continue;
        }
        if (step.contains("zone")) {
            // The Zone tool's controls: {"across": mm, "through": bool, "supports_too": bool}, any of them.
            const auto& z = step["zone"];
            if (z.contains("across")) app.zoneAcross() = std::clamp(z["across"].get<double>(), 1.0, 12.0);
            if (z.contains("through")) app.zoneThrough() = z["through"].get<bool>();
            if (z.contains("supports_too")) app.zoneSupportsToo() = z["supports_too"].get<bool>();
            continue;
        }
        if (step.contains("zones_shown")) {
            app.showZones() = step["zones_shown"].get<bool>();
            continue;
        }
        if (step.contains("zone_pick")) {
            // The nth edit (0-based) is the zone picked: its ring and size dot, and the Zone tool's controls for it.
            app.pickedZone() = step["zone_pick"].get<int>();
            if (app.pickedZone() >= 0) app.tipTool() = App::TipTool::Zone;
            continue;
        }
        if (step.contains("tip_tool")) {
            const std::string t = step["tip_tool"].get<std::string>();
            app.tipTool() = t == "add" ? App::TipTool::Add : t == "zone" ? App::TipTool::Zone : App::TipTool::Select;
            continue;
        }
        if (step.contains("tip_add_near") || step.contains("tip_zone_near") || step.contains("tip_move_near")) {
            // [tip, dx, dy]: straight up from below the plate, (dx, dy) mm from that tip; move: the tip goes there.
            const char* key = step.contains("tip_add_near") ? "tip_add_near"
                              : step.contains("tip_zone_near") ? "tip_zone_near" : "tip_move_near";
            const auto& a = step[key];
            const int i = a[0].get<int>();
            const auto& doc = app.document();
            if (!doc || !doc->supports.result || i < 0 || i >= static_cast<int>(doc->supports.result->points.size()))
                throw std::runtime_error(std::string(key) + ": no such tip");
            const fruit::Vec3 p = doc->supports.result->points[static_cast<std::size_t>(i)].pos;
            fruit::Vec3 pos, n;
            if (!app.pickModel({p.x + a[1].get<double>(), p.y + a[2].get<double>(), -10}, {0, 0, 1}, &pos, &n))
                throw std::runtime_error(std::string(key) + ": nothing above that point");
            if (std::string(key) == "tip_add_near") app.addTipAt(pos, n);
            else if (std::string(key) == "tip_zone_near") app.addZoneAt(pos, n);
            else app.moveTip(i, pos, n);
            continue;
        }
        if (step.contains("tip_select")) {
            app.selectTip(step["tip_select"].get<int>());
            continue;
        }
        if (step.contains("tip_delete_over")) {
            // Delete on every tip higher than this many mm above the plate, one after the other.
            const double z = step["tip_delete_over"].get<double>();
            for (;;) {
                app.jobs().wait();
                const auto& doc = app.document();
                if (!doc || !doc->supports.result) throw std::runtime_error("tip_delete_over: no supports");
                const auto& pts = doc->supports.result->points;
                int next = -1;
                for (std::size_t i = 0; i < pts.size() && next < 0; ++i)
                    if (pts[i].pos.z > z) next = static_cast<int>(i);
                if (next < 0) break;
                const std::size_t before = pts.size();
                app.deleteTip(next);
                app.jobs().wait();
                if (app.document()->supports.result->points.size() >= before) throw std::runtime_error("tip_delete_over: a tip stayed");
            }
            continue;
        }
        if (step.contains("tip_delete")) {
            app.deleteTip(step["tip_delete"].get<int>());
            continue;
        }
        if (step.contains("tip_resize")) {
            app.resizeTip(step["tip_resize"][0].get<int>(), step["tip_resize"][1].get<double>());
            continue;
        }
        if (step.contains("tip_pin")) {
            app.pinTip(step["tip_pin"].get<int>());
            continue;
        }
        if (step.contains("tip_undo")) {
            const auto& u = step["tip_undo"];
            if (u.is_string() && u.get<std::string>() == "all") app.undoAllTipEdits();
            else app.undoTipEdit(u.get<int>());
            continue;
        }
        if (step.contains("replace")) {
            // "Replace … on …?": true for Replace, false for Cancel.
            if (!app.replaceDialog().open) throw std::runtime_error("no question about replacing a file is open");
            app.answerReplace(step["replace"].get<bool>());
            continue;
        }
        if (step.contains("answer")) {
            // The "save before checking the image orientation?" question.
            const std::string a = step["answer"].get<std::string>();
            if (a == "save_anyway") app.savePrintAfterAsking();
            else if (a == "cancel") app.orientationAsk() = false;
            else throw std::runtime_error("unknown answer " + a);
            continue;
        }
        if (step.contains("save_target")) {
            const bool wifi = step["save_target"].get<std::string>() == "wifi";
            if (wifi && !FRUIT_WIFI) throw std::runtime_error("Wi-Fi sending is not built into this copy (FRUIT_WIFI off)");
            app.sendOverWifi() = wifi;
#if FRUIT_WIFI
            continue;
        }
        if (step.contains("mock_printer")) {
            app.useMockPrinter(step["mock_printer"].is_string() && step["mock_printer"].get<std::string>() == "silent");
            continue;
        }
        if (step.contains("search")) {
            app.findPrinters();
            continue;
        }
        if (step.contains("printer")) {
            app.send().chosen = step["printer"].get<int>() - 1;
            continue;
        }
        if (step.contains("start_print")) {
            app.send().start_print = step["start_print"].get<bool>();
            continue;
        }
        if (step.contains("send")) {
            if (step["send"].get<std::string>() == "close") app.closeSend();
            else app.sendToPrinter();
#else
            continue;
        }
        if (step.contains("mock_printer") || step.contains("search") || step.contains("printer") ||
            step.contains("start_print") || step.contains("send")) {
            throw std::runtime_error("Wi-Fi sending is not built into this copy (FRUIT_WIFI off): " + step.dump());
#endif
            continue;
        }
        if (step.contains("saved")) {
            if (step["saved"].get<std::string>() != "back") throw std::runtime_error("unknown saved step");
            app.dismissSaved();
            continue;
        }
        if (step.contains("shortcuts")) {
            app.showShortcuts(step["shortcuts"].get<bool>());
            continue;
        }
        if (step.contains("cut_plane") || step.contains("cut_keep") || step.contains("cut_apply")) {
            // The Cut tool: the plane ["z" | "x" | "y", mm], what to keep, and applying it (then "wait": "jobs").
            CutSettings& c = app.shape().cut;
            if (step.contains("cut_plane")) {
                const auto& a = step["cut_plane"];
                const std::string axis = a[0].get<std::string>();
                if (axis != "z" && axis != "x" && axis != "y") throw std::runtime_error("unknown cut axis " + axis);
                c.axis = axis == "z" ? CutAxis::Z : axis == "x" ? CutAxis::X : CutAxis::Y;
                if (app.document()) cutFit(c, app.document()->part());
                c.position = a[1].get<double>();
            } else if (step.contains("cut_keep")) {
                const std::string k = step["cut_keep"].get<std::string>();
                if (k != "both" && k != "above" && k != "below") throw std::runtime_error("unknown cut_keep " + k);
                c.keep = k == "both" ? CutKeep::Both : k == "above" ? CutKeep::Above : CutKeep::Below;
            } else {
                app.cutApply();
            }
            continue;
        }
        if (step.contains("label_set") || step.contains("label_at") || step.contains("label_apply")) {
            // The Label tool: its fields, a click on the part along a ray (printer coordinates), and applying it.
            LabelSettings& l = app.shape().label;
            if (step.contains("label_set")) {
                const auto& a = step["label_set"];
                if (a.contains("text")) l.text = a["text"].get<std::string>();
                if (a.contains("height")) l.height = a["height"].get<double>();
                if (a.contains("depth")) l.depth = a["depth"].get<double>();
                if (a.contains("engrave")) l.engrave = a["engrave"].get<bool>();
            } else if (step.contains("label_at")) {
                const auto& a = step["label_at"];
                fruit::Vec3 at, n;
                if (!app.pickModel({a[0].get<double>(), a[1].get<double>(), a[2].get<double>()},
                                   {a[3].get<double>(), a[4].get<double>(), a[5].get<double>()}, &at, &n))
                    throw std::runtime_error("label_at: meets no part");
                app.labelPick(at, n);
            } else {
                app.labelApply();
            }
            continue;
        }
        if (step.contains("combine_with") || step.contains("combine_mode") || step.contains("combine_apply")) {
            // The Combine tool: the second part (1-based, in the Parts list's order), the mode, and applying it.
            if (step.contains("combine_with")) {
                const int i = step["combine_with"].get<int>() - 1;
                const auto& doc = app.document();
                if (!doc || i < 0 || i >= static_cast<int>(doc->partCount())) throw std::runtime_error("combine_with: no such part");
                app.combinePick(doc->parts()[static_cast<std::size_t>(i)].id());
            } else if (step.contains("combine_mode")) {
                const std::string m = step["combine_mode"].get<std::string>();
                if (m != "join" && m != "subtract" && m != "overlap") throw std::runtime_error("unknown combine_mode " + m);
                app.shape().combine.mode = m == "join" ? CombineMode::Join : m == "subtract" ? CombineMode::Subtract : CombineMode::Overlap;
            } else {
                app.combineApply();
            }
            continue;
        }
        if (step.contains("busy")) {
            // A stand-in for slow work, to see its progress card: it runs, 40% done, until {"cancel_job": true}.
            app.jobs().start(
                step["busy"].get<std::string>(),
                [](const fruit::JobControl& ctl) {
                    ctl.report("", 0.4);
                    while (!ctl.cancelled()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    ctl.check();
                },
                [](std::exception_ptr) {});
            continue;
        }
        if (step.contains("cancel_job")) {
            app.jobs().cancel();
            app.jobs().wait();
            continue;
        }
        if (step.contains("wait")) {
            app.jobs().wait();
            continue;
        }
        if (step.contains("view")) {
            const std::string v = step["view"].get<std::string>();
            if (v == "top") {  // from above, the whole plate's job in view
                app.camera().lookFrom({0, -0.18f, 1});  // as steep as the camera goes, the plate square on
                app.fitView();
            } else {
                app.setView(viewFrom(v));
            }
            continue;
        }
        if (step.contains("look_at")) {
            // [x, y, z, radius]: the view turned on that point (printer mm), near enough to see that much round
            // it; [radius]: on the point it is turned on now.
            const auto& v = step["look_at"];
            if (v.size() == 1) app.camera().frame(app.camera().target(), v[0].get<float>());
            else app.camera().frame({v[0].get<float>(), v[1].get<float>(), v[2].get<float>()}, v[3].get<float>());
            continue;
        }
        if (step.contains("view_turn")) {
            const auto& v = step["view_turn"];  // [yaw, pitch] in degrees, from where the view is
            app.camera().turn(v[0].get<float>(), v[1].get<float>());
            continue;
        }
        if (step.contains("show_patch")) {
            // As the Model step's "Show the patch" link.
            const auto& doc = app.document();
            bool patched = false;
            if (doc)
                for (const Part& part : doc->parts()) patched = patched || part.check().repair.patch_faces > 0;
            if (!patched) throw std::runtime_error("show_patch: nothing was patched");
            app.showPatch();
            continue;
        }
        if (step.contains("frames")) {
            for (int i = 0, n = step["frames"].get<int>(); i < n; ++i) render();
            continue;
        }
        if (step.contains("shot")) {
            const std::string name = step["shot"].get<std::string>();
            // The checks the app starts by itself (Collisions with several
            // parts, the replay of the print with supports) are let finish,
            // so the picture doesn't depend on how fast they were.
            app.settleChecks();
            // Render until the picture stops changing (layout settles over a
            // frame or two), at most 12 frames.
            std::vector<uint8_t> prev = render(), cur;
            for (int i = 0; i < 12; ++i) {
                cur = render();
                if (cur == prev) break;
                prev.swap(cur);
            }
            if (!shot_dir.empty()) {
                const std::string path = (std::filesystem::path(shot_dir) / (name + ".png")).string();
                writePngRgba(path, pw, ph, cur);
                log::info("script: wrote " + path);
            }
            continue;
        }
        log::error("script: unknown step " + step.dump());
        return 2;
    }
    return 0;
}

}  // namespace gui
