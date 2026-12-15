// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
// The Supports step's logic: generating, checking and explaining.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cmath>
#include <filesystem>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "Document.h"
#include "ProcessTemp.h"
#include "Supports.h"
#include "mesh/AabbTree.h"
#include "mesh/Primitives.h"
#include "mesh/StlIO.h"

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gui;

namespace {

std::shared_ptr<Document> bracket() {
    const auto path = testfiles::temp() / "supports_test_bracket.stl";
    fruit::writeStl(path.string(), demoModel());
    auto doc = loadDocument(path.string(), fruit::PrinterProfile::saturn4Ultra16k(), fruit::JobControl::none());
    std::filesystem::remove(path);
    return doc;
}

// A box open on one side, stood so the opening faces sideways, like a lid on
// its edge: no support can reach the ceiling deep inside it.
std::shared_ptr<Document> sidewaysCap() {
    fruit::TriangleMesh m = fruit::makeBox({0, 0, 0}, {30, 2, 30});
    m.append(fruit::makeBox({0, 0, 0}, {30, 30, 2}));
    m.append(fruit::makeBox({0, 0, 28}, {30, 30, 30}));
    m.append(fruit::makeBox({0, 0, 0}, {2, 30, 30}));
    m.append(fruit::makeBox({28, 0, 0}, {30, 30, 30}));
    const auto path = testfiles::temp() / "supports_test_sideways_cap.stl";
    fruit::writeStl(path.string(), m);
    auto doc = loadDocument(path.string(), fruit::PrinterProfile::saturn4Ultra16k(), fruit::JobControl::none());
    std::filesystem::remove(path);
    return doc;
}

// Whether two results are the same supports, tip by tip.
bool sameSupports(const SupportResult& a, const SupportResult& b) {
    if (a.tips != b.tips || a.points.size() != b.points.size() || a.mesh.faces.size() != b.mesh.faces.size()) return false;
    for (std::size_t i = 0; i < a.points.size(); ++i)
        if (a.points[i].pos.x != b.points[i].pos.x || a.points[i].pos.y != b.points[i].pos.y ||
            a.points[i].pos.z != b.points[i].pos.z || a.points[i].tip_diameter != b.points[i].tip_diameter)
            return false;
    return true;
}

}  // namespace

TEST_CASE("Supports: a ceiling out of the raft's reach is held from the model, and says so",
          "[gui][supports][slow]") {
    const auto doc = sidewaysCap();
    const SupportResult r = generate(*doc, SupportChoices{}, {}, fruit::JobControl::none());
    CHECK(r.tree.dropped_points == 0);
    CHECK(r.on_model > 0);
    // Nothing blocks saving; the marks on the model are something to review.
    CHECK(r.count(SupportProblem::Level::Blocks) == 0);
    const SupportProblem* p = nullptr;
    for (const auto& q : r.problems)
        if (q.code == "anchor_on_model") p = &q;
    REQUIRE(p != nullptr);
    CHECK(p->level == SupportProblem::Level::Review);
    CHECK(p->count == r.on_model);
    bool said = false;
    for (const auto& c : r.checks)
        if (c.title == "No support stands on the model") {
            said = true;
            CHECK_FALSE(c.ok);
        }
    CHECK(said);
}

TEST_CASE("Supports: the checks of each part's tips move the bar as they go", "[gui][supports][slow]") {
    // Supports that stand on the model: what holds the print on the raft is checked part by part, about a planning
    // pass each. Those checks reported nothing: the bar stood where the check of the whole print had taken it (9 s
    // of 28 s, opening a job with a mold of 330,000 triangles). Now they fill the check's stretch with it.
    const auto doc = sidewaysCap();
    std::vector<std::pair<std::string, double>> seen;
    const SupportResult r = generate(*doc, SupportChoices{}, {}, fruit::JobControl([&](std::string_view stage, double f) {
                                         seen.emplace_back(std::string(stage), f);
                                     }));
    REQUIRE(r.on_model > 0);
    std::size_t tips_check = 0;
    for (std::size_t i = 0; i < seen.size(); ++i) {
        if (i > 0) CHECK(seen[i].second >= seen[i - 1].second);
        // (The planner's own stage, from a pass under the check's label: the whole print's check slices and finds
        // islands only.)
        if (seen[i].first.rfind("make|check|", 0) == 0 && seen[i].first.size() >= 6 &&
            seen[i].first.compare(seen[i].first.size() - 6, 6, "points") == 0)
            ++tips_check;
    }
    CHECK(tips_check >= 3);
}

TEST_CASE("Supports: faces only dropped tips held block saving and show where", "[gui][supports][slow]") {
    const auto doc = sidewaysCap();
    // With standing on the model turned off, as the advanced page allows.
    SupportChoices off;
    off.advanced["anchor_drop"] = 0;
    const SupportResult r = generate(*doc, off, {}, fruit::JobControl::none());
    REQUIRE(r.tree.dropped_points > 0);
    const SupportProblem* p = nullptr;
    for (const auto& q : r.problems)
        if (q.code == "unsupported") p = &q;
    REQUIRE(p != nullptr);
    CHECK(p->level == SupportProblem::Level::Blocks);
    CHECK(p->count > 0);
    CHECK(p->count <= r.tree.dropped_points);
    CHECK(p->has_where);
    // On the ceiling inside the cap.
    CHECK(p->where.z == Approx(doc->placed().bbox().max.z - 2).margin(0.2));
    CHECK(r.count(SupportProblem::Level::Blocks) >= 1);
}

TEST_CASE("Supports: on the plate, the job's own bottom layers hold what they print of the model", "[gui][supports][slow]") {
    // A block with a shelf whose underside is 0.15 mm above the plate.
    fruit::TriangleMesh m = fruit::makeBox({0, 0, 0}, {30, 8, 10});
    m.append(fruit::makeBox({5, -5, 0.15}, {25, 0.5, 3}));
    const auto path = testfiles::temp() / "supports_test_low_shelf.stl";
    fruit::writeStl(path.string(), m);
    auto doc = loadDocument(path.string(), fruit::PrinterProfile::saturn4Ultra16k(), fruit::JobControl::none());
    std::filesystem::remove(path);
    fruit::Placement p = doc->placement();
    p.on_plate = true;
    doc->edit(p);
    auto tipsUnderShelf = [&] {
        std::size_t n = 0;
        for (const auto& t : planTips(*doc, SupportChoices{}, {}, fruit::JobControl::none(), {}).points) n += t.pos.z < 0.5;
        return n;
    };
    PrintSettings& s = doc->print.settings;
    // The printer's own four bottom layers at 0.05 mm reach 0.2 mm, but two of
    // them are the typical height correction's copies under the model: 0.1 mm
    // of the model prints in them. The shelf starts above that and gets tips.
    CHECK(bottomLayersHeight(*doc) == Approx(4 * 0.05));
    CHECK(modelInBottomLayers(*doc) == Approx(2 * 0.05));
    CHECK(tipsUnderShelf() > 0);
    // With no height correction all four are the model's: the plate holds the shelf.
    s.height_correction = 0;
    CHECK(modelInBottomLayers(*doc) == Approx(4 * 0.05));
    CHECK(tipsUnderShelf() == 0);
    // The same with the typical correction and a resin with six bottom layers.
    s.height_correction = -1;
    s.bottom_layers = 6;
    CHECK(bottomLayersHeight(*doc) == Approx(6 * 0.05));
    CHECK(modelInBottomLayers(*doc) == Approx(4 * 0.05));
    CHECK(tipsUnderShelf() == 0);
    // Six at the resin's own 0.03 mm layers: the correction is three of them,
    // and the three left reach only 0.09 mm of the model.
    s.layer_height = 0.03;
    CHECK(bottomLayersHeight(*doc) == Approx(6 * 0.03));
    CHECK(modelInBottomLayers(*doc) == Approx(3 * 0.03));
    CHECK(tipsUnderShelf() > 0);
    // A correction as tall as the bottom layers leaves none of them to the model.
    s.height_correction = 0.2;
    CHECK(modelInBottomLayers(*doc) == Approx(0.0).margin(1e-12));
    CHECK(tipsUnderShelf() > 0);
    // Without values of the job's own, a sample file's count and layer height.
    s.height_correction = -1;
    s.bottom_layers = -1;
    s.layer_height = 0;
    auto sample = std::make_shared<fruit::GooHeader>();
    sample->print.bottom_layers = 8;
    sample->layer_height = 0.05f;
    s.sample = sample;
    CHECK(bottomLayersHeight(*doc) == Approx(8 * fruit::gooLayerHeight(*sample)));
    CHECK(modelInBottomLayers(*doc) == Approx(6 * fruit::gooLayerHeight(*sample)));
    CHECK(tipsUnderShelf() == 0);
}

TEST_CASE("Supports: with no raft they go out of date when the bottom layers print another part of the model, "
          "if that changes the tips",
          "[gui][supports]") {
    const auto doc = bracket();
    fruit::Placement p = doc->placement();
    p.on_plate = true;
    doc->edit(p);
    // Supports whose tips are right for exactly two of the planner's layers in the bottom layers.
    auto make = [&](int held_min, int held_max) {
        auto r = std::make_shared<SupportResult>();
        r->held_min = held_min;
        r->held_max = held_max;
        doc->supports.result = r;
        doc->supports.result_revision = doc->revision();
        doc->supports.result_settings = doc->supportSettings();
    };
    auto fresh = [&] { return doc->supports.fresh(doc->revision(), doc->supportSettings()); };
    make(2, 2);
    REQUIRE(fresh());
    PrintSettings& s = doc->print.settings;
    // 0.12 mm is still two layers under the model: the same two of its layers print in the bottom layers.
    s.height_correction = 0.12;
    CHECK(fresh());
    CHECK_FALSE(doc->supportsOutdatedByBottomLayers());
    // Three layers under it leave one of the four bottom layers to the model: tips would come out lower.
    s.height_correction = 0.15;
    CHECK_FALSE(fresh());
    CHECK(doc->supportsOutdatedByBottomLayers());
    // Put back, they count again.
    s.height_correction = -1;
    CHECK(fresh());
    // A resin with six bottom layers holds four layers of the model.
    s.bottom_layers = 6;
    CHECK_FALSE(fresh());
    CHECK(doc->supportsOutdatedByBottomLayers());
    // The same six at 0.03 mm, three of them the correction's, reach 0.09 mm of the model: the planner's
    // first two layers again, as with the printer's own values.
    s.layer_height = 0.03;
    CHECK(fresh());
    // A change to the model is another reason, and says so.
    s.height_correction = 0.3;
    REQUIRE_FALSE(fresh());
    REQUIRE(doc->supportsOutdatedByBottomLayers());
    fruit::Placement moved = doc->placement();
    moved.offset.x += 5;
    doc->edit(moved);
    CHECK_FALSE(fresh());
    CHECK_FALSE(doc->supportsOutdatedByBottomLayers());
    // Tips that are the same whatever the bottom layers hold stay up to date through all of it.
    s = PrintSettings{};
    make(0, std::numeric_limits<int>::max());
    s.height_correction = 0.3;
    s.bottom_layers = 12;
    CHECK(fresh());
    // On a raft the bottom layers are the raft's: none of it matters.
    fruit::Placement lifted = doc->placement();
    lifted.on_plate = false;
    doc->edit(lifted);
    s = PrintSettings{};
    make(2, 2);
    s.bottom_layers = 12;
    s.height_correction = 0;
    CHECK(fresh());
}

TEST_CASE("Supports: the planner says which bottom layers its tips are right for", "[gui][supports][slow]") {
    // A block with a shelf whose underside is 0.15 mm above the plate: the planner's fourth layer.
    auto shelved = [](bool shelf) {
        fruit::TriangleMesh m = fruit::makeBox({0, 0, 0}, {30, 8, 10});
        if (shelf) m.append(fruit::makeBox({5, -5, 0.15}, {25, 0.5, 3}));
        const auto path = testfiles::temp() / "supports_test_held_layers.stl";
        fruit::writeStl(path.string(), m);
        auto doc = loadDocument(path.string(), fruit::PrinterProfile::saturn4Ultra16k(), fruit::JobControl::none());
        std::filesystem::remove(path);
        fruit::Placement p = doc->placement();
        p.on_plate = true;
        doc->edit(p);
        return doc;
    };
    auto made = [](Document& d) {
        auto r = std::make_shared<SupportResult>(generate(d, d.supports.choices, {}, fruit::JobControl::none()));
        d.supports.result = r;
        d.supports.result_revision = d.revision();
        d.supports.result_settings = d.supportSettings();
        return r;
    };
    auto fresh = [](const Document& d) { return d.supports.fresh(d.revision(), d.supportSettings()); };

    // A plain block has no underside near the plate: its (no) tips are right for any bottom layers.
    const auto block = shelved(false);
    const auto none = made(*block);
    CHECK(none->held_min == 0);
    CHECK(none->held_max == std::numeric_limits<int>::max());
    block->print.settings.height_correction = 0;
    block->print.settings.bottom_layers = 20;
    CHECK(fresh(*block));

    // With the shelf, made with two layers of the model in the bottom layers: the shelf has its tips, and
    // would as long as its own layer, the fourth, stays out of them.
    const auto doc = shelved(true);
    const auto r = made(*doc);
    REQUIRE(r->tips > 0);
    CHECK(r->held_min == 0);
    CHECK(r->held_max == 3);
    PrintSettings& s = doc->print.settings;
    s.height_correction = 0.15;  // one layer of the model in them
    CHECK(fresh(*doc));
    s.height_correction = 0.05;  // three
    CHECK(fresh(*doc));
    s.height_correction = 0;  // four: the shelf prints in them now, and would get no tips
    CHECK_FALSE(fresh(*doc));
    CHECK(doc->supportsOutdatedByBottomLayers());
    // Made again for that, the plate holds the shelf: right while at least four layers are held.
    const auto again = made(*doc);
    CHECK(again->tips == 0);
    CHECK(again->held_min == 4);
    CHECK(again->held_max == std::numeric_limits<int>::max());
    s.bottom_layers = 9;
    CHECK(fresh(*doc));
    s.height_correction = -1;  // two again: the shelf needs its tips back
    s.bottom_layers = -1;
    CHECK_FALSE(fresh(*doc));
}

TEST_CASE("Supports: the demo bracket gets a raft, tips and a clean check", "[gui][supports][slow]") {
    const auto doc = bracket();
    const SupportResult r = generate(*doc, SupportChoices{}, {}, fruit::JobControl::none());
    CHECK(r.tips > 0);
    CHECK(r.tips == r.points.size());
    std::size_t by_size = 0;
    for (const auto& [d, n] : r.tip_sizes) by_size += n;
    CHECK(by_size == r.tips);
    CHECK(r.pillars > 0);
    CHECK(r.trunks >= 1);
    CHECK(r.support_ml > 0);
    CHECK_FALSE(r.mesh.empty());
    // The supports' resin: the layers of model and supports together less the model's own, so where pieces
    // overlap or sink into the model they count once (less than every piece's volume added up).
    {
        fruit::TriangleMesh all = doc->placed();
        all.append(r.mesh);
        const double print = fruit::layersVolume(fruit::sliceModel(all, kLayerHeight));
        const double model = fruit::layersVolume(fruit::sliceModel(doc->placed(), kLayerHeight));
        CHECK(r.support_ml == Approx((print - model) / 1000).epsilon(1e-9));
        CHECK(r.support_ml < r.support_sum_ml);
        CHECK(r.support_sum_ml == Approx(r.mesh.volume() / 1000).epsilon(1e-9));
        REQUIRE(r.parts.size() == 1);
        CHECK(r.parts[0].ml == r.support_ml);
    }
    // Model and supports together reach down to the plate.
    CHECK(r.size_with_supports.z == Approx(doc->placed().bbox().max.z).margin(0.01));
    REQUIRE(r.checks.size() == 6);
    CHECK(r.checks[0].title == "No part starts in mid-air");
    CHECK(r.checks[0].ok);
    CHECK(r.checks[1].title == "Raft comes off in one piece");
    CHECK(r.checks[1].ok);
    // The check after making: no support nearer the model than its gap, and no slot to keep open.
    CHECK(r.checks[2].title == "Supports keep 0.30 mm from the model");
    CHECK(r.checks[2].ok);
    CHECK(r.checks[3].title == "Slots and holes stay open");
    CHECK(r.checks[3].ok);
    // Problems come blocking first, then to review, then notes.
    for (std::size_t i = 1; i < r.problems.size(); ++i) CHECK(r.problems[i - 1].level <= r.problems[i].level);
    CHECK(r.count(SupportProblem::Level::Blocks) == 0);
}

TEST_CASE("Supports: bigger usual tips and denser spacing change the plan", "[gui][supports][slow]") {
    const auto doc = bracket();
    SupportChoices dense;
    dense.density = 2.0;
    const SupportResult a = generate(*doc, SupportChoices{}, {}, fruit::JobControl::none());
    const SupportResult b = generate(*doc, dense, {}, fruit::JobControl::none());
    CHECK(b.tips >= a.tips);
    SupportChoices big;
    big.usual_tip = 3;  // 0.6 mm
    const SupportResult c = generate(*doc, big, {}, fruit::JobControl::none());
    bool has_06 = false;
    for (const auto& [d, n] : c.tip_sizes) has_06 = has_06 || std::abs(d - 0.6) < 1e-6;
    CHECK(has_06);
}

TEST_CASE("Supports: the running card's stage and line come from what the progress says it is", "[gui][supports]") {
    CHECK(supportStages().size() == 7);
    CHECK(supportStage("plan|slice") == 0);
    CHECK(supportStage("plan|part 2/5|islands") == 1);
    CHECK(supportStage("plan|part 2/5|points") == 2);
    CHECK(supportStage("make|slice") == 3);  // the slots: not the plan's slicing
    CHECK(supportStage("make|tree") == 3);
    CHECK(supportStage("make|mesh") == 4);
    CHECK(supportStage("make|check") == 5);
    CHECK(supportStage("make|check|islands") == 5);  // the check slices and looks for islands again
    CHECK(supportStage("strengthen|replay|stress") == 6);
    CHECK(supportStage("strengthen|round 2|build 3 1|make|tree") == 6);
    CHECK(supportStage("islands") == 1);  // a bare engine stage, by its name
    CHECK(supportStage("tree") == 3);

    CHECK(supportsDoing("plan|part 2/5|islands") == "Planning part 2 of 5");
    CHECK(supportsDoing("plan|islands").empty());
    CHECK(supportsDoing("make|tree").empty());
    CHECK(supportsDoing("strengthen|replay|replays") == "Replaying the print to find tips likely to let go");
    CHECK(supportsDoing("strengthen|round 1|pick") == "Round 1 of up to 6: choosing tips to add or make bigger");
    CHECK(supportsDoing("strengthen|round 1|build 181 197|tree") == "Round 1 of up to 6: adding 181 tips and making 197 bigger");
    CHECK(supportsDoing("strengthen|round 2|build 1 0|tree") == "Round 2 of up to 6: adding 1 tip");
    CHECK(supportsDoing("strengthen|round 2|build 0 3|mesh") == "Round 2 of up to 6: making 3 tips bigger");
    CHECK(supportsDoing("strengthen|round 2|replay|stress") == "Round 2 of up to 6: replaying the print with them");
    CHECK(supportsDoing("strengthen|round 2|again|replays") == "Round 2 of up to 6: again, without the tips that made it worse");
}

TEST_CASE("Supports: the running card goes forward through every stage, the strengthening last", "[gui][supports]") {
    const auto doc = bracket();
    REQUIRE(doc);
    std::vector<int> seen;
    std::vector<double> at;
    const fruit::JobControl ctl([&](std::string_view stage, double f) {
        seen.push_back(supportStage(std::string(stage)));
        at.push_back(f);
    });
    generate(*doc, oneRaft(*doc, SupportChoices{}), {}, ctl, {}, true);
    REQUIRE(!seen.empty());
    std::set<int> stages(seen.begin(), seen.end());
    CHECK(stages == std::set<int>{0, 1, 2, 3, 4, 5, 6});
    for (std::size_t i = 1; i < seen.size(); ++i) {
        CAPTURE(i, seen[i - 1], seen[i]);
        CHECK(seen[i] >= seen[i - 1]);  // one part: never back to an earlier stage
    }
    CHECK(at.back() == 1.0);
}

TEST_CASE("Supports: every kind of tip explains itself", "[gui][supports]") {
    fruit::SupportPoint p;
    p.tip_diameter = 0.3;
    for (auto c : {fruit::PointCategory::Island, fruit::PointCategory::Overhang, fruit::PointCategory::Capacity,
                   fruit::PointCategory::Stabilization, fruit::PointCategory::Manual}) {
        p.category = c;
        CHECK_FALSE(tipWhy(p).empty());
        CHECK_THAT(tipKind(p), ContainsSubstring("0.3 mm"));
    }
    fruit::TreeConfig tc;
    fruit::SupportConfig cfg;
    // Default penetration: half the diameter within 0.08–0.2 mm.
    CHECK_THAT(tipNumbers(p, cfg, tc), ContainsSubstring("Contact depth 0.15 mm"));
    // A tip the planner made a size bigger says so; one of your own does not.
    p.category = fruit::PointCategory::Overhang;
    CHECK_THAT(tipWhy(p), !ContainsSubstring("bigger than usual"));
    p.enlarged = true;
    CHECK_THAT(tipWhy(p), ContainsSubstring("One size bigger than usual"));
    p.category = fruit::PointCategory::Manual;
    CHECK_THAT(tipWhy(p), !ContainsSubstring("bigger than usual"));
}

TEST_CASE("Advanced settings: unique keys, ranges that hold the values in use, and values that reach the engine",
          "[gui][supports]") {
    const fruit::Placement p;
    const SupportChoices none;
    const fruit::SupportConfig cfg = supportConfig(p, none);
    const fruit::TreeConfig tc = treeConfig(none);
    std::set<std::string> keys;
    std::size_t rows = 0;
    for (const AdvancedSetting& s : advancedSettings()) {
        INFO(s.label);
        ++rows;
        REQUIRE(s.help != nullptr);
        CHECK_FALSE(advancedChanged(s, none));
        if (s.kind == AdvancedSetting::Kind::Fixed) {
            CHECK(s.text != nullptr);
            CHECK(s.fields.empty());
        } else {
            CHECK_FALSE(s.fields.empty());
        }
        for (const AdvancedField& f : s.fields) {
            INFO(f.key);
            CHECK(keys.insert(f.key).second);
            REQUIRE(f.get != nullptr);
            REQUIRE(f.set != nullptr);
            const double now = f.get(cfg, tc);
            CHECK(now >= f.lo);
            CHECK(now <= f.hi);
            if (std::string(f.key) == kUsualTipKey) continue;
            // A value of the user's own reaches the planner or the tree builder.
            SupportChoices c;
            const double v = f.decimals == 0 ? std::round((f.lo + f.hi) / 2) : (f.lo + f.hi) / 2;
            c.advanced[f.key] = v;
            CHECK(f.get(supportConfig(p, c), treeConfig(c)) == Approx(v));
            CHECK_FALSE(c == none);
            CHECK(advancedChanged(s, c));
            // Out of range: held to the nearest limit.
            c.advanced[f.key] = f.hi + 1000;
            CHECK(f.get(supportConfig(p, c), treeConfig(c)) == Approx(f.hi));
        }
    }
    // The 31 on the canvas board "Supports · advanced", "Where a part starts", "Each tip's own load", and the two
    // that came from the Supports panel: "Tip spacing" and "Trunks and braces"; less the raft's thickness, edge,
    // gaps and links, which moved to the Raft page, with one row in their place that says so; and the three
    // limits that grade suction cups; and "Inside corners", where marks hide.
    CHECK(rows == 36);
    // Each tip's own load: 1 with FruitSlicer's own strengths, less with a resin's measured ones, yours over both.
    CHECK(supportConfig(p, none).tip_load_limit == Approx(1.0));
    SupportChoices measured;
    measured.profile = {{"capacity_table", {{0.3, 4.0}, {0.4, 8.0}, {0.6, 16.0}}}};
    CHECK(supportConfig(p, measured).tip_load_limit == Approx(fruit::kMeasuredTipLoadLimit));
    measured.advanced["tip_load_limit"] = 1.5;
    CHECK(supportConfig(p, measured).tip_load_limit == Approx(1.5));
    // The usual tip size lives in the choices themselves.
    SupportChoices big;
    big.usual_tip = 3;
    CHECK(supportConfig(p, big).default_tip == 3);
    CHECK(advancedChanged(advancedSettings().front(), big));
    // Tiny specks: left alone (FruitSlicer's way) or given tips.
    SupportChoices specks;
    specks.advanced["tiny_left_alone"] = 0;
    CHECK(supportConfig(p, specks).tiny_island_area == 0);
    CHECK(supportConfig(p, specks).absorb_island_area == 0);
    CHECK(cfg.tiny_island_area > 0);
}

TEST_CASE("Advanced settings: a value of your own makes the supports out of date", "[gui][supports]") {
    SupportState s;
    auto r = std::make_shared<SupportResult>();
    s.result = r;
    s.result_revision = 1;
    s.result_settings = 0;
    CHECK(s.fresh(1, 0));
    s.choices.advanced["head_length"] = 1.5;
    CHECK_FALSE(s.fresh(1, 0));
    r->setup = s.setup();  // made with it: what a result records it was made from
    r->choices = s.choices;
    CHECK(s.fresh(1, 0));
    // A part's own value does too.
    s.own[7].advanced["head_length"] = 2.0;
    CHECK_FALSE(s.fresh(1, 0));
    r->setup = s.setup();
    CHECK(s.fresh(1, 0));
    // And so does sharing a raft.
    s.shared = {{7, 8}};
    CHECK_FALSE(s.fresh(1, 0));
}

TEST_CASE("Advanced settings: every value at its lower limit, then its upper, still makes supports",
          "[gui][supports][slow]") {
    const auto doc = bracket();
    for (const bool high : {false, true}) {
        INFO((high ? "upper limits" : "lower limits"));
        SupportChoices c;
        for (const AdvancedSetting& s : advancedSettings())
            for (const AdvancedField& f : s.fields)
                if (std::string(f.key) != kUsualTipKey) c.advanced[f.key] = high ? f.hi : f.lo;
        const SupportResult r = generate(*doc, c, {}, fruit::JobControl::none());
        CHECK(r.tips > 0);
        CHECK(r.pillars > 0);
        CHECK_FALSE(r.mesh.empty());
        CHECK(r.checks.size() == 6);
        CHECK(r.tree_cfg.head_length == Approx(high ? 3.0 : 0.4));
    }
}

TEST_CASE("Supports: a hinge side adds hold away from the hinge", "[gui][supports]") {
    const fruit::Placement p;
    const SupportChoices none;
    CHECK(supportConfig(p, none).peel_bias == 0);
    SupportChoices left;
    left.hinge = fruit::HingeSide::MinusX;  // hinged on the left: peel pulls hardest on the right
    const fruit::SupportConfig cfg = supportConfig(p, left);
    CHECK(cfg.peel_bias == Approx(0.25));
    CHECK(cfg.peel_axis.x > 0.99);
    CHECK_FALSE(left == none);  // so supports made without it read out of date
}

namespace {

double dist(const fruit::Vec3& a, const fruit::Vec3& b) {
    const double dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Tips within `r` of `at`: all of them, or only the planner's.
std::size_t tipsNear(const std::vector<fruit::SupportPoint>& pts, const fruit::Vec3& at, double r, bool planners_only) {
    std::size_t n = 0;
    for (const auto& p : pts)
        n += dist(p.pos, at) <= r && (!planners_only || p.category != fruit::PointCategory::Manual);
    return n;
}

}  // namespace

TEST_CASE("Tip edits: add, move, delete, resize and pin apply on top of the planner's tips", "[gui][supports]") {
    using K = TipEdit::Kind;
    const fruit::Transform t = fruit::Transform::translation({10, 0, 5});
    std::vector<fruit::SupportPoint> planned(2);
    planned[0].pos = {10, 0, 5};
    planned[1].pos = {14, 0, 5};
    // Model coordinates: the first planned tip is at the model's origin.
    TipEdit del{K::Delete, {0, 0, 0}, {}, {0, 0, -1}, 0.4, kDeletedZone};
    TipEdit add{K::Add, {2, 1, 0}, {}, {0, 0, -1}, 0.3, 0};
    TipEdit move{K::Move, {4, 0, 0}, {4, 2, 0}, {0, 0, -1}, 0.6, kDeletedZone};
    auto pts = applyEdits(planned, {del}, t);
    REQUIRE(pts.size() == 1);
    CHECK(pts[0].pos.x == 14);
    pts = applyEdits(planned, {del, add, move}, t);
    REQUIRE(pts.size() == 2);
    CHECK(pts[0].category == fruit::PointCategory::Manual);
    CHECK(pts[0].pinned);
    CHECK(pts[0].pos.x == 12);  // the added tip, placed by the transform
    CHECK(pts[0].tip_diameter == 0.3);
    CHECK(pts[1].pos.y == 2);   // the moved one
    CHECK(pts[1].tip_diameter == 0.6);
    // Resizing or pinning replaces the planner's tip with one of your own, once.
    TipEdit resize{K::Resize, {4, 0, 0}, {}, {0, 0, -1}, 0.6, 0};
    pts = applyEdits(planned, {resize}, t);
    REQUIRE(pts.size() == 2);
    CHECK(pts[1].tip_diameter == 0.6);
    CHECK(pts[1].category == fruit::PointCategory::Manual);
    // A zone takes away every tip of the planner's within it, and none of yours.
    const TipEdit zone{K::Zone, {2, 0, 0}, {}, {}, 0.4, 2.5};
    CHECK(applyEdits(planned, {zone}, t).empty());
    pts = applyEdits(planned, {add, zone}, t);
    REQUIRE(pts.size() == 1);
    CHECK(pts[0].category == fruit::PointCategory::Manual);
    // A deleted tip's zone keeps the neighbour one sample (1 mm) away.
    std::vector<fruit::SupportPoint> close = planned;
    close[1].pos = {11, 0, 5};
    CHECK(applyEdits(close, {del}, t).size() == 1);
    const auto [title, detail] = describeEdit(del, t);
    CHECK(title == "Deleted a tip");
    CHECK_THAT(detail, ContainsSubstring("1.8 mm no-tip zone"));
    const EditCounts n = countEdits({del, add, move, resize, zone, zone});
    CHECK(n.added == 1);
    CHECK(n.moved == 1);
    CHECK(n.deleted == 1);
    CHECK(n.resized == 1);
    CHECK(n.pinned == 0);
    CHECK(n.zones == 2);
    CHECK(describeCounts(n) == "1 added, 1 moved, 1 deleted, 1 resized, 2 no-tip zones");
    CHECK(describeCounts(countEdits({resize})) == "1 resized");
}

TEST_CASE("Tip edits: while supports are made for the job's edits from the last ones' plans, the last ones count",
          "[gui][supports]") {
    using K = TipEdit::Kind;
    const auto doc = bracket();
    auto r = std::make_shared<SupportResult>();
    r->setup = doc->supports.setup();
    doc->supports.result = r;
    doc->supports.result_revision = doc->revision();
    doc->supports.result_settings = doc->supportSettings();
    auto fresh = [&] { return doc->supports.fresh(doc->revision(), doc->supportSettings()); };
    REQUIRE(fresh());
    const TipEdit del{K::Delete, {0, 0, 0}, {}, {0, 0, -1}, 0.4, kDeletedZone};
    const TipEdit add{K::Add, {2, 1, 0}, {}, {0, 0, -1}, 0.3, 0};
    // A tip edit: out of date, unless the supports for exactly these edits are being made.
    doc->supports.edits = {del};
    CHECK_FALSE(fresh());
    doc->supports.making = std::vector<TipEdit>{del};
    CHECK(fresh());
    // Another edit meanwhile: for that one.
    doc->supports.edits = {del, add};
    CHECK_FALSE(fresh());
    doc->supports.making = std::vector<TipEdit>{del, add};
    CHECK(fresh());
    // Not for a change to the model.
    fruit::Placement p = doc->placement();
    p.offset.x += 5;
    doc->edit(p);
    CHECK_FALSE(fresh());
}

TEST_CASE("Tip edits: changing a tip of yours changes the edit that made it", "[gui][supports]") {
    using K = TipEdit::Kind;
    const fruit::Transform t = fruit::Transform::translation({10, 0, 5});
    fruit::SupportPoint planner;
    planner.pos = {14, 0, 5};
    planner.normal = {0, 0, -1};
    const std::vector<fruit::SupportPoint> planned{planner};
    std::vector<TipEdit> edits;
    // Resized, then moved, then deleted: one edit all along, about the planner's tip.
    REQUIRE(recordResize(edits, planner, 0.6, t));
    CHECK_FALSE(recordResize(edits, applyEdits(planned, edits, t)[0], 0.6, t));  // the size it has
    REQUIRE(recordMove(edits, applyEdits(planned, edits, t)[0], {14, 2, 5}, {0, 0, -1}, t));
    REQUIRE(edits.size() == 1);
    CHECK(edits[0].kind == K::Move);
    CHECK(edits[0].at.x == Approx(4));
    CHECK(edits[0].to.y == Approx(2));
    CHECK(edits[0].diameter == 0.6);
    auto pts = applyEdits(planned, edits, t);
    REQUIRE(pts.size() == 1);
    CHECK(pts[0].pos.y == Approx(2));
    CHECK_FALSE(recordPin(edits, pts[0], t));  // yours are pinned already
    REQUIRE(recordDelete(edits, pts[0], t));
    REQUIRE(edits.size() == 1);
    CHECK(edits[0].kind == K::Delete);
    CHECK(edits[0].at.x == Approx(4));
    CHECK(applyEdits(planned, edits, t).empty());
    // An added tip: moving it moves the addition; deleting it undoes it.
    std::vector<TipEdit> adds{TipEdit{K::Add, {2, 1, 0}, {}, {0, 0, -1}, 0.3, 0}};
    REQUIRE(recordMove(adds, applyEdits({}, adds, t)[0], {12, 3, 5}, {0, 0, -1}, t));
    REQUIRE(adds.size() == 1);
    CHECK(adds[0].kind == K::Add);
    CHECK(adds[0].at.y == Approx(3));
    REQUIRE(recordDelete(adds, applyEdits({}, adds, t)[0], t));
    CHECK(adds.empty());
    // A changed edit goes to the end of the list.
    std::vector<TipEdit> two{TipEdit{K::Add, {2, 1, 0}, {}, {0, 0, -1}, 0.3, 0},
                             TipEdit{K::Zone, {9, 9, 0}, {}, {}, 0.4, kZoneRadius}};
    REQUIRE(recordResize(two, applyEdits({}, two, t)[0], 0.6, t));
    CHECK(two[0].kind == K::Zone);
    CHECK(two[1].diameter == 0.6);
}

TEST_CASE("Tip edits: when the tips are planned again, the planner works around them", "[gui][supports][slow]") {
    const auto doc = bracket();
    fruit::Placement p = doc->placement();
    p.rotation_deg = {0, 0, 90};
    doc->edit(p);
    const auto none = fruit::JobControl::none();
    const SupportResult plain = generate(*doc, SupportChoices{}, {}, none);
    std::vector<fruit::SupportPoint> overhang;
    for (const auto& q : plain.points)
        if (q.category == fruit::PointCategory::Overhang) overhang.push_back(q);
    REQUIRE(overhang.size() > 6);
    const fruit::Transform t = doc->part().transform();
    // Delete one of the planner's tips, resize another, and add a tip of your own
    // where the planner has a third: edits in model coordinates.
    const fruit::SupportPoint gone = overhang[0], bigger = overhang[overhang.size() / 2], yours = overhang.back();
    std::vector<TipEdit> edits;
    REQUIRE(recordDelete(edits, gone, t));
    REQUIRE(recordResize(edits, bigger, 0.6, t));
    TipEdit add;
    add.kind = TipEdit::Kind::Add;
    add.at = t.inverse().apply(yours.pos);
    add.normal = t.inverse().applyLinear(yours.normal);
    add.diameter = 0.3;
    edits.push_back(add);
    const SupportResult r = generate(*doc, SupportChoices{}, {}, none, edits);
    // The planner itself kept out of the deleted tip's zone and off your tips
    // (on its own it puts a tip at each of these places).
    CHECK(tipsNear(plain.planned, gone.pos, kDeletedZone, true) == 1);
    CHECK(tipsNear(r.planned, gone.pos, kDeletedZone, true) == 0);
    CHECK(tipsNear(r.planned, bigger.pos, 0.45, true) == 0);
    CHECK(tipsNear(r.planned, yours.pos, 0.45, true) == 0);
    // Where the planner had a tip, the deleted one's zone now has none of its tips.
    CHECK(tipsNear(r.points, gone.pos, kDeletedZone, true) == 0);
    // Your tips are there once, with no tip of the planner's on top of them.
    CHECK(tipsNear(r.points, bigger.pos, 0.45, false) == 1);
    CHECK(tipsNear(r.points, bigger.pos, 0.45, true) == 0);
    CHECK(tipsNear(r.points, yours.pos, 0.45, false) == 1);
    CHECK(tipsNear(r.points, yours.pos, 0.45, true) == 0);
    // Applied again on top of these tips (as a saved job comes back), nothing changes.
    CHECK(r.plan_edits == edits);
    CHECK(planStillFits(r.plan_edits, edits));
    const SupportResult again =
        finishWithEdits(*doc, SupportChoices{}, SupportPlan{r.planned, r.plan_warnings, r.plan_edits, r.hollow}, edits, none);
    REQUIRE(again.points.size() == r.points.size());
    for (std::size_t i = 0; i < r.points.size(); ++i) CHECK(dist(again.points[i].pos, r.points[i].pos) < 1e-9);
    // A new edit goes on top; taking one back means planning again.
    std::vector<TipEdit> more = edits;
    more.push_back(TipEdit{TipEdit::Kind::Zone, add.at, {}, {}, 0.4, kZoneRadius});
    CHECK(planStillFits(r.plan_edits, more));
    CHECK_FALSE(planStillFits(r.plan_edits, std::vector<TipEdit>(edits.begin() + 1, edits.end())));
    // Turned back, the same edits are kept to where those places now are.
    p.rotation_deg = {0, 0, 0};
    doc->edit(p);
    const fruit::Transform t0 = doc->part().transform();
    const SupportResult back = generate(*doc, SupportChoices{}, {}, none, edits);
    CHECK(tipsNear(back.planned, t0.apply(edits[0].at), kDeletedZone, true) == 0);
    CHECK(tipsNear(back.points, t0.apply(edits[0].at), kDeletedZone, true) == 0);
    CHECK(tipsNear(back.points, t0.apply(edits[1].at), 0.45, false) == 1);
    CHECK(tipsNear(back.points, t0.apply(edits[2].at), 0.45, false) == 1);
}

TEST_CASE("Tip edits: a click picks the nearest tip that can be seen, not one behind the model", "[gui][supports]") {
    // A slab; one tip on its top, one on its underside right below it, one on the underside a little way off. Seen
    // from above or from below (a flat view: the screen is x, y), the model is in front of one side's tips.
    const fruit::TriangleMesh slab = fruit::makeBox({-10, -10, 0}, {10, 10, 2});
    const fruit::AabbTree tree(slab);
    const auto tip = [](double x, double y, double z) {
        fruit::SupportPoint p;
        p.pos = {x, y, z};
        return p;
    };
    const std::vector<fruit::SupportPoint> tips{tip(0, 0, 0), tip(0, 0, 2), tip(1, 0, 0)};
    const auto screen = [](const fruit::Vec3& at, float* x, float* y) {
        *x = static_cast<float>(at.x);
        *y = static_cast<float>(at.y);
        return true;
    };
    // The model in front of a tip, from a camera far above (+1) or far below (-1) looking along z.
    const auto hiddenFrom = [&](double side) {
        return [&tree, side](const fruit::Vec3& at) {
            const fruit::Vec3 eye{at.x, at.y, side * 1000};
            const double len = fruit::norm(at - eye);
            return tree.anyHit(eye, (at - eye) / len, len - 0.05);
        };
    };
    // From above: the underside is behind the slab. The tip on top is picked, though the one below is as near.
    CHECK(pickTip(tips, screen, 0, 0, 12, hiddenFrom(+1)) == 1);
    // Only the two underside tips: both are behind the slab from above, so nothing is picked.
    CHECK(pickTip({tips[0], tips[2]}, screen, 0.2f, 0, 12, hiddenFrom(+1)) == -1);
    // From below: the underside tips can be seen, the top one is behind the slab; the nearer underside one wins.
    CHECK(pickTip(tips, screen, 0.2f, 0, 12, hiddenFrom(-1)) == 0);
    CHECK(pickTip(tips, screen, 0.9f, 0, 12, hiddenFrom(-1)) == 2);
    // A tip behind the model nearest the click does not hide a farther one that can be seen, and none out of reach
    // is picked.
    CHECK(pickTip({tips[0], tip(5, 0, 2)}, screen, 0, 0, 12, hiddenFrom(+1)) == 1);
    CHECK(pickTip({tips[0], tip(5, 0, 2)}, screen, 0, 0, 4, hiddenFrom(+1)) == -1);
    // With nothing said about the model, the nearest is picked as it always was.
    CHECK(pickTip(tips, screen, 0.9f, 0, 12, nullptr) == 2);
}

TEST_CASE("Supports: a tip built smaller than planned, or a little way off, shows as built and says why",
          "[gui][supports]") {
    // A square tube 2.1 mm wide inside (too wide to be a hole supports keep out of), open below, under a cap,
    // and a 0.5 mm gap to the model: in it only a 0.4 mm tip's shaft clears the walls.
    const double w = 1.05;
    fruit::TriangleMesh m = fruit::makeBox({-5, -5, 12}, {5, 5, 14});
    m.append(fruit::makeBox({-5, -5, 5}, {-w, 5, 12}));
    m.append(fruit::makeBox({w, -5, 5}, {5, 5, 12}));
    m.append(fruit::makeBox({-w, -5, 5}, {w, -w, 12}));
    m.append(fruit::makeBox({-w, w, 5}, {w, 5, 12}));
    const auto path = testfiles::temp() / "supports_test_tube.stl";
    fruit::writeStl(path.string(), m);
    auto doc = loadDocument(path.string(), fruit::PrinterProfile::saturn4Ultra16k(), fruit::JobControl::none());
    std::filesystem::remove(path);
    // The planner leaves a ceiling this narrow to hold itself: a 0.6 mm tip in the middle of it, by hand.
    const fruit::BBox3 b = doc->placed().bbox();
    SupportPlan plan;
    fruit::SupportPoint tip;
    tip.pos = {(b.min.x + b.max.x) / 2, (b.min.y + b.max.y) / 2, b.min.z + 7};
    tip.normal = {0, 0, -1};
    tip.tip_diameter = 0.6;
    plan.points = {tip};
    SupportChoices c;
    c.usual_tip = 3;  // 0.6 mm
    c.advanced["gap"] = 0.5;
    const SupportResult r = finishWithEdits(*doc, c, plan, {}, fruit::JobControl::none());
    CHECK(r.tree.dropped_points == 0);
    std::size_t smaller = 0;
    for (const fruit::SupportPoint& p : r.points)
        if (p.built_smaller) {
            ++smaller;
            CHECK(p.tip_diameter < 0.6 - 1e-9);  // the size built, as the card and the counts show it
            CHECK_THAT(tipWhy(p), ContainsSubstring("Built smaller than planned"));
        }
    CHECK(smaller >= 1);
    CHECK(smaller == r.tree.smaller_heads);
    bool counted = false;
    for (const auto& [d, n] : r.tip_sizes) counted = counted || d < 0.6 - 1e-9;
    CHECK(counted);
    // Moved, the card says how far.
    fruit::SupportPoint moved;
    moved.built_moved = 0.5;
    CHECK_THAT(tipWhy(moved), ContainsSubstring("0.5 mm from here"));
}

// ---- No-tip zones: the face they lie on, what they leave bare, how they are named ----

namespace {

std::shared_ptr<Document> docOfMesh(const fruit::TriangleMesh& m, const char* name) {
    const auto path = testfiles::temp() / (std::string("supports_zone_") + name + ".stl");
    fruit::writeStl(path.string(), m);
    auto doc = loadDocument(path.string(), fruit::PrinterProfile::saturn4Ultra16k(), fruit::JobControl::none());
    std::filesystem::remove(path);
    return doc;
}

// A 1 mm plate on four legs: its underside is held by tips, and no wall is near them.
fruit::TriangleMesh table() {
    fruit::TriangleMesh m = fruit::makeBox({0, 0, 6}, {20, 20, 7});
    for (double x : {0.0, 18.0})
        for (double y : {0.0, 18.0}) m.append(fruit::makeBox({x, y, 0}, {x + 2, y + 2, 6}));
    return m;
}

// A zone on the face at `at` (printer coordinates) facing `n`, on the job's one part.
TipEdit zoneOn(const Document& d, const fruit::Vec3& at, const fruit::Vec3& n, double across, bool through = false) {
    TipEdit z;
    z.kind = TipEdit::Kind::Zone;
    z.part = d.part().id();
    const fruit::Transform inv = d.part().transform().inverse();
    z.at = inv.apply(at);
    z.normal = fruit::normalized(inv.applyLinear(n));
    z.radius = across / 2;
    z.through = through;
    return z;
}

// The supports as made with `plain`'s tips and these edits on top (nothing planned again).
SupportResult onTop(const Document& d, const SupportResult& plain, const std::vector<TipEdit>& e) {
    return finishWithEdits(d, SupportChoices{}, SupportPlan{plain.planned, plain.plan_warnings, plain.plan_edits, plain.hollow},
                           e, fruit::JobControl::none());
}

const SupportProblem* problemOf(const std::vector<SupportProblem>& ps, const char* code) {
    for (const SupportProblem& p : ps)
        if (p.code == code) return &p;
    return nullptr;
}

}  // namespace

TEST_CASE("Tip edits: a zone drawn on a face takes that face's tips, a zone through the part takes the other side's too",
          "[gui][supports]") {
    const fruit::Transform t = fruit::Transform::translation({0, 0, 0});
    std::vector<fruit::SupportPoint> planned(2);
    planned[0].pos = {0, 0, 1};  // the underside of a 1 mm plate
    planned[0].normal = {0, 0, -1};
    planned[1].pos = {1, 0, 0};  // another tip on it
    planned[1].normal = {0, 0, -1};
    TipEdit z;
    z.kind = TipEdit::Kind::Zone;
    z.at = {0, 0, 2};  // on the top face, 1 mm above
    z.normal = {0, 0, 1};
    z.radius = 2.0;
    // On the top face: the underside is not in it.
    CHECK(applyEdits(planned, {z}, t).size() == 2);
    // Through the part: the one within 2 mm is.
    z.through = true;
    std::vector<RemovedTip> removed;
    const auto left = applyEdits(planned, {z}, t, &removed);
    REQUIRE(left.size() == 1);
    CHECK(left[0].pos.x == Approx(1));
    REQUIRE(removed.size() == 1);
    CHECK(removed[0].edit == 0);
    CHECK(removed[0].tip.pos.z == Approx(1));
    // A zone from an older job has no face: a ball, as before.
    z.through = false;
    z.normal = {0, 0, 0};
    CHECK(applyEdits(planned, {z}, t).size() == 1);
    // A deleted tip is recorded as taken away, a resized one is not (it is put back as yours).
    std::vector<RemovedTip> r2;
    TipEdit del{TipEdit::Kind::Delete, {1, 0, 0}, {}, {0, 0, -1}, 0.4, kDeletedZone};
    TipEdit size{TipEdit::Kind::Resize, {0, 0, 1}, {}, {0, 0, -1}, 0.6, 0};
    applyEdits(planned, {size, del}, t, &r2);
    REQUIRE(r2.size() == 1);
    CHECK(r2[0].edit == 1);
}

TEST_CASE("Tip edits: what a zone would take, and the size at which the middle is still held", "[gui][supports]") {
    std::vector<fruit::SupportPoint> shown;
    for (double x : {-6.0, -3.0, 0.0, 3.0, 6.0}) {
        fruit::SupportPoint p;
        p.pos = {x, 0, 5};
        p.normal = {0, 0, -1};
        shown.push_back(p);
    }
    shown[4].category = fruit::PointCategory::Manual;  // yours stays
    shown[2].category = fruit::PointCategory::Island;
    const ZoneEffect fx = zoneEffect(shown, {0, 0, 5}, {0, 0, -1}, 8.0, false, 3.2);
    CHECK(fx.takes == 3);  // the two within 4 mm and the one in the middle
    CHECK(fx.islands == 1);
    CHECK(fx.kept_yours == 0);
    CHECK(fx.middle_to_tip == Approx(6.0));  // the nearest left is 6 mm off
    CHECK(fx.fit_across > 0);                // and smaller, the middle is within reach
    CHECK(fx.fit_across < 8.0);
    const ZoneEffect small = zoneEffect(shown, {0, 0, 5}, {0, 0, -1}, 2.0, false, 3.2);
    CHECK(small.takes == 1);
    CHECK(small.fit_across == 0);  // nothing to shrink to: the middle is within reach already
}

TEST_CASE("Zones: a zone over the tip a small part starts on says so, naming the zone", "[gui][supports][slow]") {
    fruit::TriangleMesh m = fruit::makeBox({0, 0, 0}, {20, 20, 2});
    m.append(fruit::makeCylinder({10, 10, 9}, 1.2, 3.0, 32));  // 2.4 mm across, in mid-air
    const auto doc = docOfMesh(m, "island");
    const auto none = fruit::JobControl::none();
    const SupportResult plain = generate(*doc, SupportChoices{}, {}, none);
    fruit::Vec3 low{0, 0, 1e9};
    const fruit::BBox3 bb = doc->placed().bbox();
    for (const auto& v : doc->placed().vertices)
        if (v.z > bb.min.z + 4 && v.z < low.z) low = v;
    const fruit::Vec3 mid{0, 0, low.z};
    REQUIRE(plain.validation.floating.empty());
    const TipEdit z = zoneOn(*doc, mid, {0, 0, -1}, 3.0);
    for (const SupportResult& r : {onTop(*doc, plain, {z}), generate(*doc, SupportChoices{}, {}, none, {z})}) {
        CHECK(r.validation.floating.size() == 1);
        const std::vector<SupportProblem> ps = problemsNow(*doc, r);
        const SupportProblem* p = problemOf(ps, "island_in_zone");
        REQUIRE(p != nullptr);
        CHECK(p->level == SupportProblem::Level::Blocks);
        CHECK(p->zone == "Zone 1");
        CHECK(p->has_where);
        CHECK(p->zone_edit == 0);
        // The mid-air card is not there as well: this one says why.
        CHECK(problemOf(ps, "floating") == nullptr);
        const std::optional<SupportCheck> c = zonesCheck(*doc, r);
        REQUIRE(c.has_value());
        CHECK_FALSE(c->ok);
    }
}

TEST_CASE("Zones: drawing a zone on the supports as they are lists the spots it leaves with no tip", "[gui][supports][slow]") {
    const auto doc = docOfMesh(table(), "table");
    const auto none = fruit::JobControl::none();
    const SupportResult plain = generate(*doc, SupportChoices{}, {}, none);
    CHECK(problemOf(plain.problems, "zone_bare") == nullptr);
    CHECK_FALSE(zonesCheck(*doc, plain).has_value());  // no zones, no line
    const fruit::BBox3 bb = doc->placed().bbox();
    const fruit::Vec3 under{bb.center().x, bb.center().y, bb.min.z + 6};
    const TipEdit z = zoneOn(*doc, under, {0, 0, -1}, 10.0);
    const SupportResult r = onTop(*doc, plain, {z});
    const SupportProblem* p = problemOf(r.problems, "zone_bare");
    REQUIRE(p != nullptr);
    CHECK(p->level == SupportProblem::Level::Blocks);
    CHECK(p->zone == "Zone 1");
    CHECK(p->has_where);
    CHECK(p->count > 0);
    CHECK(p->zone_edit == 0);
    CHECK(p->zone_part == doc->part().id());
    CHECK(dist(p->zone_at, z.at) < 1e-9);
    CHECK(p->fit_mm > 0);
    CHECK(p->fit_mm < 10.0);
    CHECK(r.count(SupportProblem::Level::Blocks) >= 1);
    CHECK_FALSE(zonesCheck(*doc, r)->ok);
    // Placed anyway: still listed, to review, and the line stops failing.
    doc->supports.edits = {z};
    doc->supports.accepted_zones.push_back({z.part, z.at});
    const std::vector<SupportProblem> now = problemsNow(*doc, r);
    const SupportProblem* q = problemOf(now, "zone_bare");
    REQUIRE(q != nullptr);
    CHECK(q->accepted);
    CHECK(q->level == SupportProblem::Level::Review);
    CHECK(zonesCheck(*doc, r)->ok);
    // Planned around the zone from the start, the planner's own warning is that zone's card, with a place.
    const SupportResult again = generate(*doc, SupportChoices{}, {}, none, {z});
    const SupportProblem* a = problemOf(again.problems, "zone_bare");
    REQUIRE(a != nullptr);
    CHECK(a->zone == "Zone 1");
    CHECK(a->has_where);
    CHECK(problemOf(again.problems, "uncovered") == nullptr);
}

TEST_CASE("Zones: a support that stands on the model keeps off a zone that keeps supports off", "[gui][supports][slow]") {
    const auto doc = sidewaysCap();
    const auto none = fruit::JobControl::none();
    const SupportResult plain = generate(*doc, SupportChoices{}, {}, none);
    std::vector<fruit::Vec3> anchors;
    for (const auto& P : plain.tree.pillars)
        if (P.on_model) anchors.push_back(P.anchor_contact);
    REQUIRE(anchors.size() >= 3);
    std::vector<TipEdit> zones;
    for (std::size_t i = 0; i < 3; ++i) zones.push_back(zoneOn(*doc, anchors[i], {0, 0, 1}, 5.0));
    const SupportResult r = generate(*doc, SupportChoices{}, {}, none, zones);
    const std::vector<JobZone> jz = zonesFor(*doc, zones, nullptr, -1);
    REQUIRE(jz.size() == 3);
    std::size_t standing = 0;
    for (const auto& P : r.tree.pillars) {
        if (!P.on_model) continue;
        ++standing;
        for (const JobZone& z : jz) CHECK_FALSE(fruit::inZone(z.z, P.anchor_contact, P.anchor_normal));
    }
    CHECK(standing > 0);
    CHECK(problemOf(r.problems, "support_in_zone") == nullptr);
}

TEST_CASE("Tip edits: whether supports stay out of a zone does not plan the tips again, its size and reach do",
          "[gui][supports]") {
    TipEdit z{TipEdit::Kind::Zone, {1, 2, 3}, {}, {0, 0, -1}, 0.4, 1.5};
    TipEdit other = z;
    other.supports_too = !z.supports_too;
    CHECK(planStillFits({z}, {other}));  // the tree's, not the tips'
    other = z;
    other.radius = 2.0;
    CHECK_FALSE(planStillFits({z}, {other}));
    other = z;
    other.through = true;
    CHECK_FALSE(planStillFits({z}, {other}));
}

TEST_CASE("Supports: one cache and one model index serve a whole making, and no result changes",
          "[gui][supports][slow]") {
    const auto doc = bracket();
    const auto none = fruit::JobControl::none();
    const SupportResult first = generate(*doc, SupportChoices{}, {}, none);
    RebuildCache cache;
    const SupportResult a = finishWithEdits(*doc, first.setup, first.plans, {}, none, &cache);
    const SupportResult b = finishWithEdits(*doc, first.setup, first.plans, {}, none);
    // The same supports with the kept pieces and without.
    REQUIRE(a.points.size() == b.points.size());
    for (std::size_t i = 0; i < a.points.size(); ++i) {
        CHECK(a.points[i].id == b.points[i].id);
        CHECK(a.points[i].tip_diameter == b.points[i].tip_diameter);
    }
    CHECK(a.mesh.vertices.size() == b.mesh.vertices.size());
    CHECK(a.tree.pillars.size() == b.tree.pillars.size());
    CHECK(a.tree.heads.size() == b.tree.heads.size());
    CHECK(a.validation.volume == b.validation.volume);
    CHECK(a.validation.floating.size() == b.validation.floating.size());
    CHECK(a.support_ml == b.support_ml);
    // One index of one copy of the model, and the model's layers cut once.
    REQUIRE(cache.model);
    REQUIRE(cache.model_index);
    CHECK(cache.model_index->mesh() == cache.model.get());
    REQUIRE(cache.model_layers);
    CHECK(cache.model_layers->layer_height == kLayerHeight);
    REQUIRE(a.geometry);
    CHECK(a.geometry->model == cache.model_layers);  // (the job is not hollowed)
    REQUIRE(a.geometry->supports);
    REQUIRE(a.geometry->print);
    CHECK(fruit::layersVolume(*a.geometry->print) == a.validation.volume);
    // The supports cut alone and put with the model's layers are the print the old way cut.
    const double pixel = doc->printer.pixelX() * doc->printer.pixelY();
    const fruit::ValidationReport old = fruit::validateSupported(
        doc->placed(), a.mesh, kLayerHeight, a.cfg.link_grow, a.cfg.absorb_island_area, pixel, none, a.cfg.plate_hold_height);
    CAPTURE(old.volume, a.validation.volume, old.floating.size(), a.validation.floating.size());
    CHECK(old.layers == a.validation.layers);
    CHECK(a.validation.volume == Approx(old.volume).epsilon(1e-6));
    CHECK(a.validation.floating.size() == old.floating.size());
    // A tree built on an index made already is the tree built with its own.
    const double min_raft = fruit::minRaftThickness(doc->printer.bottom_layers, doc->printer.transition_layers, kLayerHeight);
    const fruit::SupportTree own = fruit::buildSupportTree(doc->placed(), a.points, a.tree_cfg, min_raft);
    const fruit::SupportTree shared = fruit::buildSupportTree(*cache.model, *cache.model_index, a.points, a.tree_cfg, min_raft);
    CHECK(shared.heads.size() == own.heads.size());
    CHECK(shared.pillars.size() == own.pillars.size());
    CHECK(shared.braces.size() == own.braces.size());
    CHECK(shared.mesh(a.tree_cfg).vertices.size() == own.mesh(a.tree_cfg).vertices.size());
}

TEST_CASE("Supports: generating again plans only what its plan was not made from", "[gui][supports][slow]") {
    const auto doc = bracket();
    const SupportSetup setup = doc->supports.setup();
    const auto visible = doc->visibleInPrinter();
    const auto make = [&](const SupportSetup& s, const std::vector<TipEdit>& edits, PlanCache* cache) {
        return generate(*doc, s, visible, fruit::JobControl::none(), edits, true, cache);
    };
    PlanCache cache;
    const SupportResult first = make(setup, {}, &cache);
    CHECK(cache.size() == 1);
    CHECK(cache.hits() == 0);
    // The same job again: the kept plan is the planner's own, not the strengthened one lowerPeak made of it, so
    // the supports are what a fresh plan gives.
    const SupportResult again = make(setup, {}, &cache);
    CHECK(cache.hits() == 1);
    CHECK(sameSupports(again, first));
    CHECK(sameSupports(again, make(setup, {}, nullptr)));
    // A label that changes nothing (a preset's name): nothing is planned again.
    SupportSetup renamed = setup;
    renamed.choices.raft_preset.name = "another name";
    CHECK(sameSupports(make(renamed, {}, &cache), first));
    CHECK(cache.hits() == 2);

    // What the plan is made from, each changed alone: the plan is made again, and is what a fresh one is.
    const auto replans = [&](const char* what, const SupportSetup& s, const std::vector<TipEdit>& edits) {
        INFO(what);
        const std::size_t hits = cache.hits();
        const SupportResult r = make(s, edits, &cache);
        CHECK(cache.hits() == hits);
        CHECK(sameSupports(r, make(s, edits, nullptr)));
    };
    SupportSetup tip = setup;
    tip.choices.usual_tip = 3;  // a planner setting
    replans("tip size", tip, {});
    SupportSetup how = setup;
    how.choices.how_many = 4;
    replans("how many", how, {});
    SupportSetup route = setup;
    route.choices.advanced["route"] = 20;  // a tree setting: supportLengthsOnModel builds the tree with it
    replans("route", route, {});
    SupportSetup merge = setup;
    merge.choices.merge = false;
    replans("merge", merge, {});
    SupportSetup raft = setup;
    raft.choices.raft.thickness = setup.choices.raft.thickness + 0.5;  // the raft is part of that tree
    replans("raft", raft, {});
    TipEdit zone;
    zone.kind = TipEdit::Kind::Zone;
    zone.part = doc->parts()[0].id();
    zone.at = {0, 0, 5};
    zone.radius = kZoneRadius;
    replans("a zone", setup, {zone});
    // The part moved.
    fruit::Placement p = doc->placement();
    p.offset.x += 7;
    doc->edit(p);
    replans("moved", setup, {});
}
