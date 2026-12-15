// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#pragma once
// What may not print. The print is replayed layer by layer for a job's
// supports (stability/Stability.h), off the UI thread, and what that finds is
// put in the words and colours the screens show. No UI here.
//
// Nothing here stops a print from being saved: the strengths behind it are
// borrowed until a resin's tips plate is fitted, and the bending is an upper
// limit. It says where to look.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/JobControl.h"
#include "geometry/Vec.h"
#include "mesh/TriangleMesh.h"
#include "stability/Stability.h"

namespace gui {

class Document;
struct SupportResult;
struct PrintGeometry;
struct LayerImage;

// How likely, as the screens colour it: from 1 in 20, 1 in 5 and 1 in 2.
// Under 1 in 20 nothing is shown.
enum class RiskBand { None, May, Likely, VeryLikely };
inline constexpr double kRiskShownFrom = 0.05, kRiskLikelyFrom = 0.2, kRiskVeryLikelyFrom = 0.5;
RiskBand riskBand(double chance);
unsigned riskColour(RiskBand b);  // 0xRRGGBB (None: 0)

// Less of the model than this going with a place counts as the model staying held (mm³).
inline constexpr double kRiskLosesModel = fruit::kCountsAsLost;
// A tip shows when it carries clearly more than it is trusted with: this many
// times that load. (A fitted table trusts a tip with a load at which about 1
// in 18 already lets go, so a tip at just its rated load is not news.)
inline constexpr double kRiskTipOverTrust = 1.1;

// One place worth a look.
struct RiskPlace {
    enum class Kind {
        ThinPlace,  // the model's own cross-section, pulled apart or bent
        Tips,       // every tip that may let go: one place for all of them, with what goes with them
        Skin,       // a fresh layer reaching past what holds it
        MidAir,     // starts with nothing under it
        Sliver,     // held by less than a tip's width of contact
        Support,    // a support's own rod
    };
    Kind kind = Kind::ThinPlace;
    RiskBand band = RiskBand::None;
    double chance = 0;
    std::string title;  // "Thin place, 22.8 mm up"
    std::string brief;  // "Very likely to break · 160 mm³ would be lost"
    // What the Checks row says when this is the only place and "1 place may
    // not print" would say too little ("": nothing of its own).
    std::string headline;
    // The card's rows: what it holds, when it is at its worst, why, and what
    // goes with it. `note`: what is not known about it ("" for most).
    std::string holds, when, why, if_goes, note;
    fruit::Vec3 at;       // printer coordinates
    int layer = -1;       // the layer printing when it is at its worst (0-based, from the model's first; -1: none)
    double lost_mm3 = 0;  // of the model, when it goes (Tips: in the replays in which model went with them)
    int tips = 0;         // Tips: how many
};

// ---- The heatmap: every spot of the model in a colour for how likely it is
// not to print (lost with what breaks under it, or its own skin never forming),
// or, by HeatOf::Breaks, how likely a break is to start at the joint under it.
// The replay gives one chance for each island of a layer, and the skins (a
// fresh layer reaching past what holds it) their own within one: so the
// colours change from layer to layer, and across a layer only along a skin.
// In kHeatSteps steps: fine (under 1 in 100, the model's own colour, never
// painted), a small chance (from 1 in 100), then the places' own bands: may,
// likely and very likely, from 1 in 20, 1 in 5 and 1 in 2, in their colours.
inline constexpr int kHeatSteps = 5;
enum class HeatOf { Lost, Breaks };
int heatStep(double chance);          // 0 (fine) .. kHeatSteps - 1
unsigned heatStepColour(int step);    // 0xRRGGBB (step 0, fine: the model's own grey)
const char* heatStepName(int step);   // "fine", "small chance", "may", "likely", "very likely"
// The chance each step starts from, as the legend names it (step 1 on).
struct HeatMark {
    double chance;
    const char* label;
};
const std::vector<HeatMark>& heatMarks();
// A joint is one layer thin, too thin to see on the model: where a break may
// start is painted this far above and below it (mm), the likeliest on top.
inline constexpr double kBreakBand = 0.5;
// The model's surface by step, printer coordinates. Step 0 is left out: the
// model is drawn in that colour itself, so only what is warmer is painted.
struct HeatPaint {
    fruit::TriangleMesh steps[kHeatSteps];
    bool any() const;
};

// A tip to colour in the view.
struct RiskTip {
    fruit::Vec3 at;
    double diameter = 0.4;
    RiskBand band = RiskBand::May;
};

struct RiskReport {
    std::shared_ptr<const fruit::StabilityResult> result;
    std::vector<RiskPlace> places;  // what would take part of the model with it first, then the likeliest
    std::size_t places_found = 0;   // places.size(), and those left off a very long list
    std::vector<RiskTip> tips;      // every tip with a chance of 1 in 20 or more of letting go
    bool borrowed = true;           // the tip strengths are FruitSlicer's own, not measured for this resin
    bool cups = false;              // a cup open to the vat pulls by suction in some layer
    int replays = 0;
    // By layer: how close the weakest place is to letting go while that layer
    // prints (1: half of such places would), and the layer where it is closest.
    std::vector<float> closeness;
    int riskiest_layer = -1;
    double lost_mm3[3] = {0, 0, 0};  // the model's volume that may, is likely and is very likely not to print
    // The heatmap, by HeatOf (Lost, Breaks): the surface by step, and each layer's likeliest spot.
    HeatPaint heat[2];
    std::vector<float> layer_heat[2];
    double seconds = 0;
    // The layers it was worked on, with the model's parts and the print's cups (null: none kept); for the
    // next check of the same supports (SupportResult::geometry).
    std::shared_ptr<const PrintGeometry> geometry;
};

// The Checks row: green with nothing to show, else what to look at.
struct RiskHeadline {
    bool ok = true;
    bool tips_only = false;  // only tips may let go, and the model stays held without them
    std::string title, detail;
};
RiskHeadline riskHeadline(const RiskReport& r);
// What the strengths behind it are worth, in a sentence (the line under the row).
std::string riskStrengthsNote(const RiskReport& r);
// The same in a few words, for over the view: that it is a guide, and the guess it moves most with.
std::string riskStrengthsBrief(const RiskReport& r);

// Replays the print for `sup`, the supports of `doc` as it is now. Progress:
// cutting the layers up to 0.2, the replay up to 0.9, then the paint
// (`paint` false: no paint, for the numbers alone). `weaker`: the resin taken
// as that many times weaker than its values, its tips, its layers and its
// fresh skins alike (lowerPeak's check; 1 for what the app shows).
// `kept`: what one check hands the next of the same job (lowerPeak's rounds),
// filled in here as it is worked out: the model's own layers, cut once (a
// hollowed model's are its own), and the model's parts as the replay found
// them in the layers it used, which only the supports change.
struct ModelKept {
    std::shared_ptr<const fruit::LayerStack> layers;
    std::shared_ptr<const fruit::LayerStack> parts_of;  // the layers `parts` are of
    double link_grow = 0;                                // ... and how they were linked
    std::shared_ptr<const fruit::IslandGraph> parts;
};
// With `sup.geometry` the layers, the model's parts and the cups it has are used, not worked out again.
RiskReport checkRisk(const Document& doc, const SupportResult& sup, const fruit::JobControl& ctl, bool paint = true,
                     double weaker = 1.0, ModelKept* kept = nullptr);
// The paint of a report made with `paint` false (the rest of checkRisk's last step, for the same document).
void paintRisk(const Document& doc, RiskReport& report, const fruit::JobControl& ctl);

// Its places from the engine's result (checkRisk does this; apart, for tests).
// `usable` is the share of a tip's half-fail load it is trusted with.
void findRiskPlaces(const fruit::StabilityResult& res, double usable, RiskReport& out);
// The heatmap of `mesh` (the model's surface, printer coordinates) for the
// replay `res` (checkRisk does this; apart, for tests).
void paintHeat(const fruit::TriangleMesh& mesh, const fruit::StabilityResult& res, HeatOf of, HeatPaint& out,
               const fruit::JobControl& ctl);
// A layer's picture, as heat: how much of each pixel is print of each step
// (step 0, the print that is fine, included). `layer` counts from the model's
// first layer.
struct RiskLayerHeat {
    std::vector<std::uint8_t> cover[kHeatSteps];
    bool any = false;
};
RiskLayerHeat heatRiskLayer(const fruit::StabilityResult& res, int layer, const LayerImage& grid, HeatOf of);
// Each layer's likeliest spot, by the same measure: for the strip beside the layers.
std::vector<float> heatByLayer(const fruit::StabilityResult& res, HeatOf of);

}  // namespace gui
