// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "Print.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <system_error>

#include "Document.h"
#include "Hollows.h"
#include "Layers.h"
#include "core/OutFile.h"
#include "raster/Rasterizer.h"
#include "support/SupportSettings.h"

namespace gui {

std::shared_ptr<const fruit::GooHeader> loadSample(const std::string& path) {
    auto h = std::make_shared<const fruit::GooHeader>(fruit::readGooHeader(path));
    // Exposures are for one printer's light: a file made for another is no guide.
    const fruit::PrinterProfile pr = fruit::PrinterProfile::saturn4Ultra16k();
    if (h->res_x != pr.res_x || h->res_y != pr.res_y) {
        const std::string who = h->printer_name.empty() ? std::string("another printer") : h->printer_name;
        throw std::runtime_error("This file was made for " + who + " (" + std::to_string(h->res_x) + " × " +
                                 std::to_string(h->res_y) + " pixels). FruitSlicer needs one made for the " +
                                 fruit::GooHeader{}.printer_name + " (" + std::to_string(pr.res_x) + " × " +
                                 std::to_string(pr.res_y) + ").");
    }
    return h;
}

bool fitsPlate(const fruit::PrinterProfile& pr, const fruit::BBox3& b) {
    const double e = 1e-6;
    return std::max(std::abs(b.min.x), std::abs(b.max.x)) <= pr.build_x / 2 + e &&
           std::max(std::abs(b.min.y), std::abs(b.max.y)) <= pr.build_y / 2 + e && b.min.z >= -e &&
           b.max.z <= pr.build_z + e;
}

fruit::GooPrintRequest printRequest(const PrintSettings& s, double layer_height) {
    fruit::GooPrintRequest r;
    r.layer_height = layer_height;
    r.settings_from = s.sample.get();
    r.exposure = s.exposure;
    r.bottom_exposure = s.bottom_exposure;
    r.bottom_layers = s.bottom_layers;
    r.transition_layers = s.transition_layers;
    r.own_layer_height = s.layer_height;
    r.wait_before_lift = s.wait_before_lift;
    r.wait_after_retract = s.wait_after_retract;
    r.bottom_wait_before_lift = s.bottom_wait_before_lift;
    r.bottom_wait_after_retract = s.bottom_wait_after_retract;
    r.light_power = s.light_power;
    r.flip_x = s.flip_x;
    r.flip_y = s.flip_y;
    return r;
}

namespace {

// The print's bottom layers: how many, and how tall each is. The job's own
// values, else the sample file's, else the printer's.
struct BottomLayers {
    int count = 0;
    double height = 0;
};

BottomLayers bottomLayers(const Document& doc) {
    const PrintSettings& s = doc.print.settings;
    BottomLayers b;
    b.count = s.bottom_layers >= 0 ? s.bottom_layers
              : s.sample           ? static_cast<int>(s.sample->print.bottom_layers)
                                   : doc.printer.bottom_layers;
    b.height = s.layer_height > 0 ? s.layer_height : s.sample ? fruit::gooLayerHeight(*s.sample) : kLayerHeight;
    return b;
}

}  // namespace

bool onVolume(const std::string& path, const platform::Volume& v) {
    if (v.path.empty() || path.empty()) return false;
    namespace fs = std::filesystem;
    const fs::path file = fs::path(path).lexically_normal(), root = fs::path(v.path).lexically_normal();
    auto f = file.begin();
    for (auto r = root.begin(); r != root.end(); ++r) {
        if (r->empty()) continue;  // the drive written with a slash at the end
        if (f == file.end()) return false;
#if defined(_WIN32)
        if (_wcsicmp(r->c_str(), f->c_str()) != 0) return false;  // Windows names don't care about case
#else
        if (*r != *f) return false;
#endif
        ++f;
    }
    return f != file.end();  // a file on it, not the drive itself
}

std::string driveHolding(const std::string& path, const std::vector<platform::Volume>& drives) {
    for (const platform::Volume& v : drives)
        if (onVolume(path, v)) return v.name.empty() ? v.path : v.name;
    return "";
}

double bottomLayersHeight(const Document& doc) {
    const BottomLayers b = bottomLayers(doc);
    return b.count * b.height;
}

double resinDensity(const PrintEdits& e) { return e.density > 0 ? e.density : fruit::GooExportOptions{}.resin_density; }

double heightCorrection(const PrintEdits& e) {
    return e.height_correction >= 0 ? e.height_correction : fruit::kDefaultHeightCorrection;
}

double modelInBottomLayers(const Document& doc) {
    const BottomLayers b = bottomLayers(doc);
    // The correction's copies of the first layer print first, as bottom layers: the model's own layers get the rest.
    const int under = fruit::heightCorrectionLayers(heightCorrection(doc.print.settings), b.height);
    return std::max(0, b.count - under) * b.height;
}

double bottomLightRatio(const PrintSettings& s) {
    const double e = s.exposure > 0 ? s.exposure : s.sample ? s.sample->print.exposure : 0;
    const double b = s.bottom_exposure > 0 ? s.bottom_exposure : s.sample ? s.sample->print.bottom_exposure : 0;
    return e > 0 && b > 0 ? b / e : 0;
}

int baseLayers(const Document& doc, double layer_height) {
    if (!doc.anyOnPlate()) return 0;  // under the whole print, rafts too: one first layer for all
    return fruit::heightCorrectionLayers(heightCorrection(doc.print.settings), layer_height);
}

PrintPlan planPrint(const Document& doc, const LayerResult& layers, double raft_top, const PrintSettings& s) {
    PrintPlan p;
    p.fits = fitsPlate(doc.printer, layers.bounds);
    const fruit::GooPrintRequest r = printRequest(s, layers.layers ? layers.layers->layer_height : kLayerHeight);
    try {
        p.setup = fruit::buildGooSetup(doc.printer, r);
    } catch (const std::exception&) {
        p.why_not = s.sample ? "The SatelLite file has no exposure times. Type them in."
                             : "Choose a SatelLite .goo saved for this printer, or type the exposure times.";
        return p;
    }
    p.ready = true;
    p.layer_height = fruit::gooLayerHeight(p.setup.header);
    const double job_h = layers.layers ? layers.layers->layer_height : kLayerHeight;
    p.reslice = std::abs(p.layer_height - job_h) > 1e-6;
    // The height correction is whole layers of the print file's height.
    const int base = baseLayers(doc, p.layer_height);
    p.base_layers = static_cast<std::size_t>(base);
    const double extra = base * p.layer_height - layers.base_layers * job_h;
    p.height = layers.top + extra;
    p.layers = static_cast<std::size_t>(std::ceil(p.height / p.layer_height - 1e-9));
    fruit::BBox3 b = layers.bounds;
    b.max.z += extra;
    p.fits = fitsPlate(doc.printer, b);
    p.resin_ml = layers.resin_ml;
    fruit::GooExportOptions o;
    o.resin_density = p.density = resinDensity(s);
    p.resin_g = p.resin_ml * o.resin_density;
    p.print_time_s = fruit::estimatePrintSeconds(p.setup.header, static_cast<uint32_t>(p.layers), o);
    const fruit::GooHeader& h = p.setup.header;
    p.raft_needed = fruit::minRaftThickness(h.print.bottom_layers, h.print.transition_layers, p.layer_height);
    p.raft_thick_enough = doc.allOnPlate() || raft_top + 1e-9 >= p.raft_needed;
    return p;
}

namespace {

// "a. b", without doubling a full stop that `a` already has.
std::string sentences(std::string a, const std::string& b) {
    while (!a.empty() && (a.back() == ' ' || a.back() == '\n' || a.back() == '\r')) a.pop_back();
    if (!a.empty() && a.back() != '.') a += '.';
    return a.empty() ? b : a + " " + b;
}

std::string keptNote(const std::string& path) {
    return "The " + std::filesystem::path(path).filename().string() + " that was already there is as it was.";
}

// Rethrows the error being handled, saying so when the file that was
// already at `path` is still there, untouched.
[[noreturn]] void rethrowSaying(const std::string& path, bool replacing) {
    std::error_code ec;
    const bool kept = replacing && std::filesystem::is_regular_file(path, ec);
    try {
        throw;
    } catch (const fruit::Cancelled&) {
        throw;
    } catch (const std::system_error& e) {
        if (kept && e.code() == std::errc::no_space_on_device)
            throw std::runtime_error("There isn't room on the drive for the new file next to the old one, which "
                                     "stays until the new one is written and checked. " +
                                     keptNote(path) + " Make room on the drive, then save again.");
        if (kept) throw std::runtime_error(sentences(e.what(), keptNote(path)));
        throw;
    } catch (const std::exception& e) {
        if (kept) throw std::runtime_error(sentences(e.what(), keptNote(path)));
        throw;
    }
}

}  // namespace

SaveResult saveChecked(const std::string& path, const fruit::JobControl& ctl,
                       const std::function<fruit::GooExportResult(const fruit::JobControl&)>& write) {
    const auto t0 = std::chrono::steady_clock::now();
    std::error_code ec;
    const bool replacing = std::filesystem::is_regular_file(path, ec);
    const std::string part = fruit::partPath(path);
    SaveResult r;
    r.path = part;  // read back where it was written
    try {
        r.written = write(ctl);
        readBack(r, ctl.sub(0.85, 1.0));
    } catch (...) {
        rethrowSaying(path, replacing);
    }
    if (replacing && !r.good) {
        // Not worth the file it would replace.
        std::filesystem::remove(part, ec);
        throw std::runtime_error("The new file did not read back as it was written, so it was not kept. " +
                                 keptNote(path) + " Save it again. If it fails twice, the drive may be failing: "
                                 "try another one.");
    }
    try {
        fruit::replaceFile(part, path);
    } catch (...) {
        rethrowSaying(path, replacing);
    }
    r.path = path;
    r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return r;
}

SaveResult savePrint(const Document& doc, const LayerResult& layers, const fruit::TriangleMesh& supports,
                     const PrintPlan& plan, const std::string& path, bool removable, const fruit::JobControl& ctl) {
    if (!plan.ready) throw std::runtime_error(plan.why_not);
    return saveChecked(path, ctl, [&](const fruit::JobControl& c) {
        fruit::TriangleMesh all = doc.placed();
        all.append(supports);
        fruit::GooExportOptions o;
        o.sync_to_device = removable;
        o.resin_density = plan.density;
        o.staged = true;
        // On the plate: the height correction's layers, at the print file's height.
        const int base = baseLayers(doc, fruit::gooLayerHeight(plan.setup.header));
        if (plan.reslice && layers.hollow) {
            // The same again at the sample's layer height: the model hollowed
            // or filled as before, with the same holes, and the supports.
            const double h = fruit::gooLayerHeight(plan.setup.header);
            HollowChoices hc = layers.hollow->choices;
            hc.auto_holes = false;
            const HollowPlan again = planHollow(doc, hc, layers.hollow->holes, h, c.sub(0.0, 0.3));
            fruit::LayerStack print =
                fruit::unionLayers(*again.layers, fruit::sliceModel(supports, h, nullptr, 0, c.sub(0.3, 0.4)));
            fruit::addBaseLayers(print, base);
            return fruit::exportGooLayers(print, &all, plan.setup.header, plan.setup.grid, o, path, c.sub(0.4, 0.85));
        }
        if (plan.reslice) {
            // The sample's exposures are for its layer height: cut the layers again.
            fruit::LayerStack print =
                fruit::sliceModel(all, fruit::gooLayerHeight(plan.setup.header), nullptr, 0, c.sub(0.0, 0.4));
            fruit::addBaseLayers(print, base);
            return fruit::exportGooLayers(print, &all, plan.setup.header, plan.setup.grid, o, path, c.sub(0.4, 0.85));
        }
        return fruit::exportGooLayers(*layers.layers, &all, plan.setup.header, plan.setup.grid, o, path,
                                      c.sub(0.0, 0.85));
    });
}

void readBack(SaveResult& r, const fruit::JobControl& ctl) {
    try {
        r.check = fruit::verifyGoo(r.path, ctl);
    } catch (...) {
        // Cancelled or unreadable: a file that was not checked is not left
        // looking saved.
        std::error_code ec;
        std::filesystem::remove(r.path, ec);
        throw;
    }
    r.volume_matches = r.written.volume_mm3 > 0 &&
                       std::abs(r.check.volume_mm3 - r.written.volume_mm3) <= 0.005 * r.written.volume_mm3;
    r.good = r.check.checksums_ok && r.check.footer_ok && r.check.layers == r.written.layers && r.volume_matches &&
             r.check.grey_values == 0;
}

SaveResult saveMeshPrint(const fruit::TriangleMesh& mesh, const fruit::GooPrintSetup& setup, const std::string& path,
                         bool removable, const fruit::JobControl& ctl) {
    return saveChecked(path, ctl, [&](const fruit::JobControl& c) {
        fruit::GooExportOptions o;
        o.sync_to_device = removable;
        o.staged = true;
        return fruit::exportGoo(mesh, setup.header, setup.grid, o, path, c.sub(0.0, 0.85));
    });
}

}  // namespace gui
