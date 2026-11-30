// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
// The Print step's logic: settings, the plan, saving and reading back.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <system_error>

#include "Document.h"
#include "Layers.h"
#include "Print.h"
#include "ProcessTemp.h"
#include "Supports.h"
#include "mesh/Primitives.h"
#include "mesh/StlIO.h"

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gui;

namespace {

// A folder of this test process's own: ctest runs the cases side by side,
// and a shared box.stl could be read while another case rewrites it.
std::filesystem::path tmp(const char* name) { return testfiles::temp() / name; }

std::shared_ptr<Document> box() {
    const auto path = tmp("print_box.stl");
    fruit::writeStl(path.string(), fruit::makeBox({0, 0, 0}, {10, 8, 3}));
    return loadDocument(path.string(), fruit::PrinterProfile::saturn4Ultra16k(), fruit::JobControl::none());
}

// A SatelLite-like sample: 0.03 mm layers, its own exposures.
std::string sample003() {
    fruit::GooPrintRequest r;
    r.layer_height = 0.03;
    r.exposure = 1.5;
    r.bottom_exposure = 27.5;
    r.bottom_layers = 6;
    r.transition_layers = 6;
    const fruit::GooPrintSetup s = fruit::buildGooSetup(fruit::PrinterProfile::saturn4Ultra16k(), r);
    const auto path = tmp("sample_003.goo").string();
    fruit::exportGoo(fruit::makeBox({-2, -2, 0}, {2, 2, 1}), s.header, s.grid, fruit::GooExportOptions{}, path);
    return path;
}

}  // namespace

TEST_CASE("Print: no exposures, no print file", "[gui][print]") {
    const auto doc = box();
    const LayerResult lr = sliceLayers(*doc, {}, 0.0, fruit::JobControl::none());
    const PrintPlan p = planPrint(*doc, lr, 0.0, PrintSettings{});
    CHECK_FALSE(p.ready);
    CHECK_THAT(p.why_not, ContainsSubstring("SatelLite"));
}

TEST_CASE("Print: typed exposures plan, save and read back", "[gui][print]") {
    const auto doc = box();  // raised 5 mm: 8 mm tall in all
    const LayerResult lr = sliceLayers(*doc, {}, 0.0, fruit::JobControl::none());
    PrintSettings s;
    s.exposure = 2.5;
    s.bottom_exposure = 30;
    const PrintPlan p = planPrint(*doc, lr, 1.0, s);
    REQUIRE(p.ready);
    CHECK_FALSE(p.reslice);
    CHECK(p.layer_height == Approx(0.05));
    CHECK(p.layers == 160);
    CHECK(p.print_time_s > 160 * 2.5);
    CHECK(p.raft_thick_enough);  // 1 mm raft against 8 × 0.05 mm
    CHECK(p.resin_g == Approx(p.resin_ml * 1.15));
    CHECK(p.fits);
    // Supports reaching past the plate's edge (it is 211.68 mm wide) block the print.
    LayerResult wide = lr;
    wide.bounds.max.x = 106;
    CHECK_FALSE(planPrint(*doc, wide, 1.0, s).fits);

    const auto path = tmp("box.goo").string();
    const SaveResult r = savePrint(*doc, lr, {}, p, path, false, fruit::JobControl::none());
    CHECK(std::filesystem::exists(path));
    CHECK(r.written.layers == 160);
    CHECK(r.check.layers == 160);
    CHECK(r.check.checksums_ok);
    CHECK(r.check.grey_values == 0);
    CHECK(r.volume_matches);
    CHECK(r.check.volume_mm3 == Approx(240.0).epsilon(0.02));  // 10 × 8 × 3 mm
    CHECK(r.good);
}

TEST_CASE("Print: a 0.03 mm sample cuts the layers again at its height", "[gui][print]") {
    const auto doc = box();
    const LayerResult lr = sliceLayers(*doc, {}, 0.0, fruit::JobControl::none());
    PrintSettings s;
    s.sample_path = sample003();
    s.sample = loadSample(s.sample_path);
    const PrintPlan p = planPrint(*doc, lr, 1.0, s);
    REQUIRE(p.ready);
    CHECK(p.reslice);
    CHECK(p.layer_height == Approx(0.03));
    CHECK(p.layers == static_cast<std::size_t>(std::ceil(8.0 / 0.03 - 1e-9)));
    // 6 bottom + 6 transition layers of 0.03 mm need 0.36 mm of raft.
    CHECK(p.raft_needed == Approx(0.36));
    const auto path = tmp("box_003.goo").string();
    const SaveResult r = savePrint(*doc, lr, {}, p, path, false, fruit::JobControl::none());
    CHECK(r.written.layers == p.layers);
    CHECK(r.check.checksums_ok);
    CHECK(r.volume_matches);
    // A raft thinner than the bottom layers is flagged.
    CHECK_FALSE(planPrint(*doc, lr, 0.2, s).raft_thick_enough);
}

TEST_CASE("Print: a bar flat on the plate with tips just above it fits the plate", "[gui][print][slow]") {
    // Like a dish rack's side bar: 10 mm tall, flat on the plate, with stubs
    // out to one side whose undersides are 1 mm up. The tips under them
    // stand on the plate, so model and supports stay inside it.
    fruit::TriangleMesh m = fruit::makeBox({0, 0, 0}, {150, 8, 10});
    for (int i = 0; i < 7; ++i) m.append(fruit::makeBox({5 + i * 21.0, -6, 1}, {9 + i * 21.0, 0.5, 4}));
    const auto path = tmp("print_bar.stl");
    fruit::writeStl(path.string(), m);
    const auto doc = loadDocument(path.string(), fruit::PrinterProfile::saturn4Ultra16k(), fruit::JobControl::none());
    fruit::Placement p = doc->placement();
    p.on_plate = true;
    doc->edit(p);
    const SupportResult sup = generate(*doc, SupportChoices{}, {}, fruit::JobControl::none());
    REQUIRE(sup.tips > 0);
    CHECK(sup.validation.floating.empty());
    CHECK(sup.size_with_supports.z == Approx(10.0).margin(1e-6));
    const LayerResult lr = sliceLayers(*doc, sup.mesh, 0.0, fruit::JobControl::none(), sup.hollow);
    CHECK(lr.bounds.min.z >= -1e-9);
    CHECK(lr.bounds.size().z == Approx(10.1).margin(1e-6));  // 10 mm and 0.10 mm of height correction
    CHECK(fitsPlate(doc->printer, lr.bounds));
    CHECK(planPrint(*doc, lr, 0.0, PrintSettings{}).fits);
}

TEST_CASE("Print: cancelling while the file is read back leaves no file", "[gui][print]") {
    const auto doc = box();
    const LayerResult lr = sliceLayers(*doc, {}, 0.0, fruit::JobControl::none());
    PrintSettings s;
    s.exposure = 2.5;
    s.bottom_exposure = 30;
    const PrintPlan p = planPrint(*doc, lr, 1.0, s);
    REQUIRE(p.ready);
    const auto path = tmp("cancelled.goo").string();
    std::filesystem::remove(path);
    // Cancel as soon as the read-back starts: the file is complete by then.
    std::shared_ptr<fruit::JobControl> ctl;
    bool verifying = false;
    ctl = std::make_shared<fruit::JobControl>([&](std::string_view stage, double) {
        if (stage == "verify" && !verifying) {
            verifying = true;
            ctl->cancel();
        }
    });
    CHECK_THROWS_AS(savePrint(*doc, lr, {}, p, path, false, *ctl), fruit::Cancelled);
    CHECK(verifying);
    CHECK_FALSE(std::filesystem::exists(path));
}

namespace {

void put(const std::string& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << text;
}

std::string got(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

std::set<std::string> names(const std::filesystem::path& dir) {
    std::set<std::string> out;
    for (const auto& e : std::filesystem::directory_iterator(dir)) out.insert(e.path().filename().string());
    return out;
}

// A folder of this case's own with an old print file in it, as on a USB
// drive that has one of that name already.
std::string oldFileIn(const char* folder) {
    const auto dir = tmp(folder);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "box.goo").string();
    put(path, "the old print file");
    return path;
}

struct BoxToSave {
    std::shared_ptr<Document> doc = box();
    LayerResult lr = sliceLayers(*doc, {}, 0.0, fruit::JobControl::none());
    PrintPlan plan;
    BoxToSave() {
        PrintSettings s;
        s.exposure = 2.5;
        s.bottom_exposure = 30;
        plan = planPrint(*doc, lr, 1.0, s);
    }
};

// A control that cancels the first time `stage` reports.
std::shared_ptr<fruit::JobControl> cancelAt(const std::string& stage, bool& reached) {
    auto ctl = std::make_shared<fruit::JobControl>();
    *ctl = fruit::JobControl([w = std::weak_ptr<fruit::JobControl>(ctl), stage, &reached](std::string_view s, double) {
        if (s == stage && !reached) {
            reached = true;
            if (auto c = w.lock()) c->cancel();
        }
    });
    return ctl;
}

}  // namespace

TEST_CASE("Print: saving over a file of that name replaces it once the new one is written and read back",
          "[gui][print][replace]") {
    const BoxToSave b;
    REQUIRE(b.plan.ready);
    const std::string path = oldFileIn("replace_ok");
    const SaveResult r = savePrint(*b.doc, b.lr, {}, b.plan, path, true, fruit::JobControl::none());
    CHECK(r.good);
    CHECK(r.path == path);
    CHECK(r.written.layers == 160);
    CHECK(r.written.bytes == std::filesystem::file_size(path));
    CHECK(fruit::readGooHeader(path).layer_count == 160);  // the new file, whole
    CHECK(names(std::filesystem::path(path).parent_path()) == std::set<std::string>{"box.goo"});  // no .part, no .old
}

TEST_CASE("Print: cancelling a save over a file keeps the old file as it was", "[gui][print][replace]") {
    const BoxToSave b;
    REQUIRE(b.plan.ready);
    const std::string stage = GENERATE(std::string("rasterize"), std::string("verify"));  // writing, reading back
    const std::string path = oldFileIn("replace_cancel");
    bool reached = false;
    const auto ctl = cancelAt(stage, reached);
    CHECK_THROWS_AS(savePrint(*b.doc, b.lr, {}, b.plan, path, false, *ctl), fruit::Cancelled);
    CHECK(reached);
    CHECK(got(path) == "the old print file");
    CHECK(names(std::filesystem::path(path).parent_path()) == std::set<std::string>{"box.goo"});
}

TEST_CASE("Print: a new file that doesn't read back as written never replaces the old one", "[gui][print][replace]") {
    const BoxToSave b;
    REQUIRE(b.plan.ready);
    // A writer whose file decodes to half the volume it reports: as if the drive had lost data.
    auto badWrite = [&](const std::string& path) {
        return [&b, path](const fruit::JobControl& c) {
            fruit::GooExportOptions o;
            o.staged = true;
            fruit::GooExportResult res = fruit::exportGooLayers(*b.lr.layers, nullptr, b.plan.setup.header,
                                                                b.plan.setup.grid, o, path, c.sub(0.0, 0.85));
            res.volume_mm3 *= 2;
            return res;
        };
    };
    const std::string path = oldFileIn("replace_bad");
    try {
        saveChecked(path, fruit::JobControl::none(), badWrite(path));
        FAIL("no error");
    } catch (const std::runtime_error& e) {
        CHECK_THAT(e.what(), ContainsSubstring("did not read back as it was written"));
        CHECK_THAT(e.what(), ContainsSubstring("The box.goo that was already there is as it was."));
    }
    CHECK(got(path) == "the old print file");
    CHECK(names(std::filesystem::path(path).parent_path()) == std::set<std::string>{"box.goo"});
    // With nothing there, it is saved, and the result says what is wrong with it (the Saved page warns).
    std::filesystem::remove(path);
    const SaveResult r = saveChecked(path, fruit::JobControl::none(), badWrite(path));
    CHECK_FALSE(r.good);
    CHECK_FALSE(r.volume_matches);
    CHECK(std::filesystem::exists(path));
}

TEST_CASE("Print: a save over a file that fails says the old file is as it was", "[gui][print][replace]") {
    const std::string path = oldFileIn("replace_fails");
    auto failWith = [](std::exception_ptr e) {
        return [e](const fruit::JobControl&) -> fruit::GooExportResult { std::rethrow_exception(e); };
    };
    auto message = [&](std::exception_ptr e) {
        try {
            saveChecked(path, fruit::JobControl::none(), failWith(e));
        } catch (const std::runtime_error& err) {
            return std::string(err.what());
        }
        return std::string("(no error)");
    };
    // A full drive: both files must fit while the new one is checked.
    const std::string full = message(std::make_exception_ptr(
        std::system_error(std::make_error_code(std::errc::no_space_on_device), "cannot write " + path)));
    CHECK_THAT(full, ContainsSubstring("isn't room on the drive for the new file next to the old one"));
    CHECK_THAT(full, ContainsSubstring("The box.goo that was already there is as it was."));
    // Any other error keeps its reason.
    const std::string io = message(std::make_exception_ptr(std::runtime_error("cannot write " + path + ": I/O error")));
    CHECK(io == "cannot write " + path + ": I/O error. The box.goo that was already there is as it was.");
    CHECK(got(path) == "the old print file");
    // With no file there, nothing is added.
    std::filesystem::remove(path);
    CHECK(message(std::make_exception_ptr(std::runtime_error("cannot write x: I/O error"))) ==
          "cannot write x: I/O error");
}

TEST_CASE("Print: a test plate saved over an older one replaces it", "[gui][print][replace]") {
    fruit::GooPrintRequest req;
    req.exposure = 2.5;
    req.bottom_exposure = 30;
    const fruit::GooPrintSetup setup = fruit::buildGooSetup(fruit::PrinterProfile::saturn4Ultra16k(), req);
    const std::string path = oldFileIn("replace_plate");
    const SaveResult r =
        saveMeshPrint(fruit::makeBox({-5, -5, 0}, {5, 5, 1}), setup, path, false, fruit::JobControl::none());
    CHECK(r.good);
    CHECK(fruit::readGooHeader(path).layer_count == r.written.layers);
    CHECK(names(std::filesystem::path(path).parent_path()) == std::set<std::string>{"box.goo"});
}

namespace {

std::shared_ptr<Document> boxOnPlate(double correction) {
    const auto doc = box();
    fruit::Placement p = doc->placement();
    p.on_plate = true;
    doc->edit(p);
    doc->print.settings.height_correction = correction;  // the job's print setting, from its resin
    return doc;
}

PrintSettings typed() {
    PrintSettings s;
    s.exposure = 2.5;
    s.bottom_exposure = 30;
    return s;
}

}  // namespace

TEST_CASE("Height correction: an on-plate job has n more layers, a raft job does not", "[gui][print][correction]") {
    const std::size_t flat = sliceLayers(*boxOnPlate(0.0), {}, 0.0, fruit::JobControl::none()).layers->size();
    CHECK(flat == 60);  // 3 mm at 0.05 mm
    const auto doc = boxOnPlate(0.10);
    const LayerResult lr = sliceLayers(*doc, {}, 0.0, fruit::JobControl::none());
    CHECK(lr.layers->size() == 62);
    CHECK(lr.base_layers == 2);
    CHECK(lr.top == Approx(3.1));
    CHECK(lr.area.front() == Approx(80.0).margin(0.5));  // the first layer, copied
    CHECK(lr.area[2] == Approx(80.0).margin(0.5));
    CHECK(lr.resin_ml == Approx(0.248).margin(0.002));
    CHECK(lr.bounds.max.z == Approx(3.1));
    CHECK(lr.raft_layers == 0);
    const PrintPlan plan = planPrint(*doc, lr, 0.0, typed());
    REQUIRE(plan.ready);
    CHECK(plan.layers == 62);
    CHECK(plan.height == Approx(3.1));
    // 0.15 mm is 3 layers; the placed model is the same height either way.
    const auto doc3 = boxOnPlate(0.15);
    CHECK(sliceLayers(*doc3, {}, 0.0, fruit::JobControl::none()).layers->size() == 63);
    CHECK(doc3->placed().bbox().max.z == Approx(3.0));
    // A raft job (the box lifted 5 mm) is not corrected, whatever the setting.
    const auto lifted = box();
    lifted->print.settings.height_correction = 0.3;
    const LayerResult raft = sliceLayers(*lifted, {}, 1.0, fruit::JobControl::none());
    CHECK(raft.layers->size() == 160);
    CHECK(raft.base_layers == 0);
    CHECK(raft.raft_layers == 20);
}

TEST_CASE("Height correction: a taller print still has to fit the build height", "[gui][print][correction]") {
    const auto doc = boxOnPlate(0.10);
    LayerResult lr = sliceLayers(*doc, {}, 0.0, fruit::JobControl::none());
    // Its layers are the print's height: 0.10 mm more than the model.
    CHECK(lr.bounds.max.z == Approx(3.1));
    CHECK(fruit::checkFit(doc->part().mesh(), doc->placement(), doc->printer).top == Approx(3.0));
    CHECK(planPrint(*doc, lr, 0.0, typed()).fits);
    lr.bounds.max.z = doc->printer.build_z + 0.01;
    CHECK_FALSE(planPrint(*doc, lr, 0.0, typed()).fits);
}

TEST_CASE("Height correction: the saved print file has the extra layers", "[gui][print][correction]") {
    const auto doc = boxOnPlate(0.10);
    const LayerResult lr = sliceLayers(*doc, {}, 0.0, fruit::JobControl::none());
    const PrintPlan p = planPrint(*doc, lr, 0.0, typed());
    REQUIRE(p.ready);
    const auto path = tmp("correct_box.goo").string();
    const SaveResult r = savePrint(*doc, lr, {}, p, path, false, fruit::JobControl::none());
    CHECK(r.written.layers == 62);
    CHECK(r.check.layers == 62);
    CHECK(r.check.checksums_ok);
    CHECK(r.volume_matches);
    CHECK(r.good);
    CHECK(r.check.volume_mm3 == Approx(248.0).epsilon(0.02));  // 10 × 8 × 3.1 mm
    const fruit::GooFileInfo back = fruit::readGoo(path);
    REQUIRE(back.layers.size() == 62);
    CHECK(back.rle[0] == back.rle[1]);
    CHECK(back.rle[1] == back.rle[2]);

    // Corrected by 0: the print is the model's own layers.
    const auto none = boxOnPlate(0.0);
    const LayerResult lr0 = sliceLayers(*none, {}, 0.0, fruit::JobControl::none());
    const PrintPlan p0 = planPrint(*none, lr0, 0.0, typed());
    const auto path0 = tmp("uncorrected_box.goo").string();
    const SaveResult r0 = savePrint(*none, lr0, {}, p0, path0, false, fruit::JobControl::none());
    CHECK(r0.written.layers == 60);
    CHECK(r0.check.volume_mm3 == Approx(240.0).epsilon(0.02));
}

TEST_CASE("Height correction: a sample at another layer height gets it in its own layers", "[gui][print][correction]") {
    const auto doc = boxOnPlate(0.10);
    const LayerResult lr = sliceLayers(*doc, {}, 0.0, fruit::JobControl::none());
    PrintSettings s;
    s.sample_path = sample003();
    s.sample = loadSample(s.sample_path);
    const PrintPlan p = planPrint(*doc, lr, 0.0, s);
    REQUIRE(p.ready);
    REQUIRE(p.reslice);
    // 3 mm at 0.03 mm is 100 layers, and 0.10 mm is 3 layers of 0.03 mm (0.09 mm).
    CHECK(p.base_layers == 3);
    CHECK(p.layers == 103);
    CHECK(p.height == Approx(3.09));
    const auto path = tmp("correct_box_003.goo").string();
    const SaveResult r = savePrint(*doc, lr, {}, p, path, false, fruit::JobControl::none());
    CHECK(r.written.layers == 103);
    CHECK(r.check.layers == 103);
    CHECK(r.check.checksums_ok);
    CHECK(r.volume_matches);
}

TEST_CASE("Height correction: a print setting; changing it cuts the layers again, not the supports",
          "[gui][print][correction]") {
    const auto doc = boxOnPlate(0.10);
    auto sup = std::make_shared<SupportResult>();
    sup->choices = doc->supports.choices;
    sup->edits = doc->supports.edits;
    doc->supports.result = sup;
    doc->supports.result_revision = doc->revision();
    doc->supports.result_settings = doc->supportSettings();
    doc->layers.result = std::make_shared<const LayerResult>(sliceLayers(*doc, {}, 0.0, fruit::JobControl::none()));
    doc->layers.for_supports = doc->supports.result;
    REQUIRE(doc->layersFresh());
    doc->saved = doc->stamp();
    const int rev = doc->revision();

    doc->print.settings.height_correction = 0.15;
    CHECK(doc->revision() == rev);  // the supports are still up to date
    CHECK(doc->supports.fresh(doc->revision(), doc->supportSettings()));
    CHECK_FALSE(doc->layersFresh());  // 3 layers now, the layers were cut with 2
    CHECK(doc->unsaved());

    doc->print.settings.height_correction = -1;  // not set: the typical 0.10 mm, 2 layers again
    CHECK(heightCorrection(doc->print.settings) == Approx(0.10));
    CHECK(doc->layersFresh());

    // With a raft nothing is added, so no setting puts the layers out of date.
    fruit::Placement p = doc->placement();
    p.on_plate = false;
    doc->edit(p);
    CHECK(baseLayers(*doc, kLayerHeight) == 0);
    doc->print.settings.height_correction = 0.4;
    CHECK(baseLayers(*doc, kLayerHeight) == 0);
}

TEST_CASE("Print: a file saved through the folder dialog onto a USB drive counts as on that drive", "[gui][print]") {
    const std::vector<platform::Volume> drives = {{"DISK_IMG", "/Volumes/DISK_IMG", "MS-DOS (FAT32)", 0},
                                                  {"ELEGOO", "/Volumes/ELEGOO/", "", 0}};
    CHECK(driveHolding("/Volumes/DISK_IMG/DishRack5.goo", drives) == "DISK_IMG");
    CHECK(driveHolding("/Volumes/DISK_IMG/prints/a.goo", drives) == "DISK_IMG");
    CHECK(driveHolding("/Volumes/ELEGOO/a.goo", drives) == "ELEGOO");
    CHECK(driveHolding("/Volumes/DISK_IMG2/a.goo", drives).empty());  // another drive, whose name starts the same
    CHECK(driveHolding("/Users/me/Documents/a.goo", drives).empty());
    CHECK(driveHolding("/Volumes/DISK_IMG/a.goo", {}).empty());
}

#ifdef _WIN32
TEST_CASE("Print: on Windows a file is on its drive whatever its slashes and letter case", "[gui][print]") {
    const std::vector<platform::Volume> drives = {{"ELEGOO (E:)", "E:\\", "FAT32", 0}};
    CHECK(driveHolding("E:\\DishRack5.goo", drives) == "ELEGOO (E:)");
    CHECK(driveHolding("e:\\prints\\a.goo", drives) == "ELEGOO (E:)");
    CHECK(driveHolding("E:/prints/a.goo", drives) == "ELEGOO (E:)");
    CHECK(driveHolding("F:\\a.goo", drives).empty());
    CHECK(driveHolding("C:\\Users\\me\\a.goo", drives).empty());
    CHECK(driveHolding("E:\\", drives).empty());  // the drive itself is no file on it
}
#endif
