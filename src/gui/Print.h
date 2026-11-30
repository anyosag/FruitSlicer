// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#pragma once
// The Print step's work: the print file's settings, what saving would write,
// and saving it with a read-back check. No UI here.

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/JobControl.h"
#include "formats/GooExport.h"
#include "formats/GooFile.h"
#include "formats/GooSetup.h"
#include "geometry/BBox.h"
#include "mesh/TriangleMesh.h"
#include "platform/Platform.h"
#include "printer/PrinterProfile.h"

namespace gui {

class Document;
struct LayerResult;

// Print settings of your own, over a sample's (or the printer's own and
// FruitSlicer's defaults): each applies when set. Waits and light power
// apply to bottom and normal layers alike (the bottom layers can have waits
// of their own). The lift and retract are not offered: the vat tilts, and
// the file keeps the sample's, or FruitSlicer's 0.05 mm, the placeholder
// SatelLite writes. A resin keeps them; a job copies them with the rest.
struct PrintEdits {
    double exposure = 0, bottom_exposure = 0;        // s, > 0
    int bottom_layers = -1, transition_layers = -1;  // >= 0
    double layer_height = 0;                         // mm, > 0: over the sample's
    // After the light (before the vat tilts away) and before it (after the
    // vat is back). The file's "wait after lift" is not offered: the vat
    // tilts, there is no lift to wait after.
    double wait_before_lift = -1, wait_after_retract = -1;  // s, >= 0
    // The bottom layers' own waits, s, >= 0; < 0: as the other layers.
    double bottom_wait_before_lift = -1, bottom_wait_after_retract = -1;
    int light_power = -1;                            // 1-255
    double density = 0;                              // g/ml, > 0: for the resin's weight
    // mm, >= 0: added under a model standing on the plate (no raft), because
    // the printer squashes the first layers; < 0: FruitSlicer's typical 0.10.
    double height_correction = -1;
    bool operator==(const PrintEdits&) const = default;
    bool any() const { return !(*this == PrintEdits{}); }
};

// Where exposure and motion settings come from: a SatelLite .goo saved for
// this printer (its settings are copied), or values typed in (the edits,
// which override the sample's). The engine never guesses exposures.
struct PrintSettings : PrintEdits {
    std::string sample_path;
    std::shared_ptr<const fruit::GooHeader> sample;
    // The image orientation fix the check confirmed (the app fills these in
    // from the printer's settings; they are not the job's).
    bool flip_x = false, flip_y = false;
};

// The engine's request for these settings; `layer_height` is the job's
// (used without a sample or an edited one).
fruit::GooPrintRequest printRequest(const PrintSettings& s, double layer_height);
// How high above the plate the job's bottom layers reach: their count times
// the print's layer height, each the job's own value, else the sample file's,
// else the printer's. Needs no exposure times.
double bottomLayersHeight(const Document& doc);
// How much of a model that stands on the plate prints in those bottom layers,
// mm from its underside: their height less the height correction's layers,
// which go under the model and are bottom layers themselves. 0 when the
// correction takes them all.
double modelInBottomLayers(const Document& doc);
// How many times the light of the other layers the bottom layers get (their
// exposure over the others'), from the edits or the sample; 0: not known.
double bottomLightRatio(const PrintSettings& s);
// The resin density for the weight: the edited one, else FruitSlicer's.
double resinDensity(const PrintEdits& e);
// The height correction, mm: the edited one, else FruitSlicer's typical value.
double heightCorrection(const PrintEdits& e);
// Whole layers of `layer_height` added under `doc`'s models for the height
// correction of its print settings: none with a raft.
int baseLayers(const Document& doc, double layer_height);

// Reads a sample's header; throws std::runtime_error with a readable message.
std::shared_ptr<const fruit::GooHeader> loadSample(const std::string& path);

// The name of the drive in `drives` that `path` is on ("" for none): a file
// saved through the folder dialog onto a USB drive counts as saved to it.
std::string driveHolding(const std::string& path, const std::vector<platform::Volume>& drives);
// Whether `path` is on the drive `v`: compared folder by folder, so a file on
// "/Volumes/DISK_IMG2" is not on "/Volumes/DISK_IMG"; on Windows "e:/prints/a.goo"
// is on "E:\" whichever slashes and letter case either is written with.
bool onVolume(const std::string& path, const platform::Volume& v);

// Inside the printer's build volume (the plate is centred on the origin).
bool fitsPlate(const fruit::PrinterProfile& printer, const fruit::BBox3& b);

struct PrintPlan {
    bool ready = false;    // a print file can be written
    std::string why_not;   // otherwise, what is missing
    fruit::GooPrintSetup setup;
    double layer_height = 0;   // of the print file (the sample's, when there is one)
    bool reslice = false;      // differs from the job's layers: saving cuts them again
    std::size_t layers = 0;
    std::size_t base_layers = 0;  // of those, copies of the first layer (height correction)
    double height = 0;         // mm
    double resin_ml = 0, resin_g = 0;
    double density = 1.15;     // g/ml, for the weight (written in the file too)
    double print_time_s = 0;   // estimate
    double raft_needed = 0;    // bottom + transition layers' thickness
    bool raft_thick_enough = true;
    bool fits = true;          // model and supports inside the build volume
};

PrintPlan planPrint(const Document& doc, const LayerResult& layers, double raft_top, const PrintSettings& s);

struct SaveResult {
    std::string path;
    fruit::GooExportResult written;
    fruit::GooVerifyResult check;
    bool volume_matches = false;  // read back within 0.5 % of what was written
    bool good = false;            // every check passed: checksums, footer, layer count, volume, no grey
    double seconds = 0;
};

// Writes the print file (forced onto the drive when `removable`), reads it
// back, then puts it at `path` (see saveChecked). Progress: writing to 0.85,
// then "verify". On failure or cancel no new file is left, and a file that
// was already at `path` is as it was.
SaveResult savePrint(const Document& doc, const LayerResult& layers, const fruit::TriangleMesh& supports,
                     const PrintPlan& plan, const std::string& path, bool removable, const fruit::JobControl& ctl);
// The same for a mesh already where it prints (a test plate).
SaveResult saveMeshPrint(const fruit::TriangleMesh& mesh, const fruit::GooPrintSetup& setup, const std::string& path,
                         bool removable, const fruit::JobControl& ctl);
// What both do. `write` writes the print file to fruit::partPath(path) (an
// export with `staged` set), with progress to 0.85; it is read back there,
// and only then put in place of `path` (fruit::replaceFile). So a file that
// is already at `path` stays until the new one is whole and checked, and is
// replaced only by one that read back good: otherwise the new one is removed
// and this throws, saying the old one is as it was. With no file there, one
// that read back with problems is put in place and the result says what.
SaveResult saveChecked(const std::string& path, const fruit::JobControl& ctl,
                       const std::function<fruit::GooExportResult(const fruit::JobControl&)>& write);
// Reads back the print file at `r.path` and fills in the checks; a file
// that can't be read, or a cancel, leaves no file.
void readBack(SaveResult& r, const fruit::JobControl& ctl);

}  // namespace gui
