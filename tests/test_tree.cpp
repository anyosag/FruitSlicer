// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include <algorithm>
#include <cmath>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "layers/LayerStack.h"
#include "mesh/Placement.h"
#include "mesh/Primitives.h"
#include "printer/PrinterProfile.h"
#include "support/PointGenerator.h"
#include "support/SupportGeometry.h"
#include "support/SupportTree.h"
#include "support/SupportValidator.h"

using namespace fruit;
using Catch::Approx;

namespace {

struct Built {
    TriangleMesh model, supports;
    std::vector<SupportPoint> points;
    SupportTree tree;
    ValidationReport check;
};

Built build(TriangleMesh m, double elevation = 5.0, const TreeConfig& tc = {}) {
    placeOnPlate(m, {0, 0, 0}, elevation);
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    Built b;
    b.model = m;
    b.points = generateSupportPoints(m, cfg).points;
    b.tree = buildSupportTree(m, b.points, tc, PrinterProfile::saturn4Ultra16k().minRaftThickness());
    b.supports = b.tree.mesh(tc);
    b.check = validateSupported(m, b.supports, 0.1, cfg.link_grow);
    return b;
}

}  // namespace

TEST_CASE("plate on supports: every point routed, nothing floats, raft is one piece", "[tree]") {
    const Built b = build(makeBox({0, 0, 0}, {20, 20, 2}));
    CHECK(b.tree.dropped_points == 0);
    CHECK(b.tree.heads.size() == b.points.size());
    CHECK(b.check.floating.empty());
    // Raft pads joined by links: one connected piece on the plate.
    CHECK(b.check.first_layer_islands == 1);
    CHECK(b.tree.pillars.size() <= b.tree.heads.size());
    for (const auto& P : b.tree.pillars) CHECK_FALSE(P.on_model);
    // Pillars stand on the raft and reach up to their heads.
    for (const auto& P : b.tree.pillars) CHECK(P.bottom >= b.tree.raft_top);
}

TEST_CASE("heads never pass through the model", "[tree]") {
    // A plate with a wall hanging below one edge: tips next to the wall must
    // tilt away from it rather than through it.
    TriangleMesh m = makeBox({0, 0, 3}, {20, 10, 5});
    m.append(makeBox({0, 0, 0}, {1, 10, 3.2}));
    const Built b = build(m);
    CHECK(b.tree.dropped_points == 0);
    CHECK(b.check.floating.empty());
    AabbTree tree(b.model);
    for (const auto& h : b.tree.heads) {
        // The junction (end of the head) keeps clear of the model.
        CHECK(tree.closest(h.junction).distance >= h.spec.shaft_diameter / 2 + 0.1);
    }
}

TEST_CASE("overhang above a lower part routes around it instead of standing on it", "[tree]") {
    // A low block with a shelf above that sticks out 6 mm past it on one
    // side and only 1 mm on the other: tips under the narrow side must route
    // diagonally out to a clear drop.
    TriangleMesh m = makeBox({0, 0, 0}, {10, 10, 6});
    m.append(makeBox({-1, -1, 6}, {16, 11, 8}));
    const Built b = build(m);
    CHECK(b.tree.dropped_points == 0);
    CHECK(b.check.floating.empty());
    size_t on_model = 0;
    for (const auto& P : b.tree.pillars) on_model += P.on_model;
    CHECK(on_model == 0);
}

TEST_CASE("tall supports get braces outside the flex zone", "[tree]") {
    const Built b = build(makeBox({0, 0, 0}, {30, 30, 2}), 30.0);
    CHECK_FALSE(b.tree.braces.empty());
    TreeConfig tc;
    for (const auto& r : b.tree.braces) {
        const double top = std::max(r.a.z, r.b.z);
        double nearest_head = 1e9;
        for (const auto& h : b.tree.heads)
            if (distance(h.junction.xy(), r.a.xy()) < 1e-6 || distance(h.junction.xy(), r.b.xy()) < 1e-6)
                nearest_head = std::min(nearest_head, h.junction.z);
        if (nearest_head < 1e9) CHECK(top <= nearest_head - tc.flex_zone + 1e-6);
    }
    CHECK(b.check.floating.empty());
}

TEST_CASE("branching merges pillars into fewer trunks without touching the model", "[tree]") {
    TriangleMesh m = makeBox({0, 0, 0}, {24, 24, 2});
    placeOnPlate(m, {0, 0, 0}, 20.0);
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    const auto pts = generateSupportPoints(m, cfg).points;
    TreeConfig flat;
    flat.merge_pillars = false;
    TreeConfig branch;
    const double raft = PrinterProfile::saturn4Ultra16k().minRaftThickness();
    const SupportTree a = buildSupportTree(m, pts, flat, raft);
    const SupportTree b = buildSupportTree(m, pts, branch, raft);
    CHECK(b.trunks() < a.trunks());
    CHECK_FALSE(b.branches.empty());
    // Every trunk carries at most the configured number of tips.
    for (const auto& P : b.pillars)
        if (!P.merged && !P.on_model) CHECK(P.tips <= branch.max_tips_per_trunk);
    // Branch rods keep clear of the model.
    AabbTree tree(m);
    for (const auto& r : b.branches)
        for (int k = 0; k <= 10; ++k) {
            const Vec3 q = r.a + (r.b - r.a) * (k / 10.0);
            CHECK(tree.closest(q).distance >= r.diameter / 2 + branch.clearance - 1e-6);
        }
    const ValidationReport v = validateSupported(m, b.mesh(branch), 0.1, cfg.link_grow);
    CHECK(v.floating.empty());
    CHECK(v.first_layer_islands == 1);
}

namespace {

// A box open on one side, stood so the opening faces sideways (+Y), like a
// lid stood on its edge: 30 mm cube, 2 mm walls. Tips on the ceiling deep
// inside have no clear drop (the floor is 26 mm below) and no way out.
TriangleMesh sidewaysCap() {
    TriangleMesh m = makeBox({0, 0, 0}, {30, 2, 30});  // back wall
    m.append(makeBox({0, 0, 0}, {30, 30, 2}));         // floor
    m.append(makeBox({0, 0, 28}, {30, 30, 30}));       // ceiling
    m.append(makeBox({0, 0, 0}, {2, 30, 30}));         // side walls
    m.append(makeBox({28, 0, 0}, {30, 30, 30}));
    return m;
}

// Supports that stand on the model: none (`drop` 0), or only on short drops.
TreeConfig standingUpTo(double drop) {
    TreeConfig tc;
    tc.max_model_anchor_drop = drop;
    return tc;
}

// How near the model a pillar's shaft comes, beyond its own surface.
double shaftGap(const AabbTree& tree, const Pillar& P) {
    double gap = 1e9;
    for (double z = P.top; z >= P.bottom; z -= 0.25) gap = std::min(gap, tree.closest({P.xy.x, P.xy.y, z}).distance);
    return gap - P.diameter / 2;
}

// How near the model a pillar's foot comes, beyond its own surface: the cone
// from its width where it stands up to the shaft's.
double footGapOf(const AabbTree& tree, const Pillar& P, const TreeConfig& tc, double raft_top) {
    const double base = P.base_diameter > 0 ? std::max(P.base_diameter, P.diameter) : tc.base_diameter;
    double gap = 1e9;
    for (double z = raft_top + 0.01; z < raft_top + tc.base_height; z += 0.05) {
        const double t = (z - raft_top) / tc.base_height;
        gap = std::min(gap, tree.closest({P.xy.x, P.xy.y, z}).distance - (base / 2 + (P.diameter / 2 - base / 2) * t));
    }
    return gap;
}

}  // namespace

TEST_CASE("on the plate, a support's foot keeps clear of the model beside it", "[tree]") {
    // A block standing on the plate with two shelves 3 mm up, like mounting
    // tabs: one sticks out 6 mm, the other only 1.6 mm, so the supports under
    // it stand right beside the block's wall.
    TriangleMesh m = makeBox({0, 0, 0}, {30, 8, 10});
    m.append(makeBox({8, -6, 3}, {22, 0.5, 6}));
    m.append(makeBox({8, 7.5, 3}, {22, 9.6, 6}));
    placeOnPlate(m, {0, 0, 0}, 0.0);
    SupportConfig cfg;
    cfg.layer_height = 0.05;
    cfg.on_plate = true;
    const auto pts = generateSupportPoints(m, cfg).points;
    TreeConfig tc;
    tc.raft = RaftStyle::None;
    const SupportTree t = buildSupportTree(m, pts, tc, 0.0);
    REQUIRE(t.trunks() > 0);
    CHECK(t.dropped_points == 0);
    const AabbTree tree(m);
    std::size_t reported = 0, narrowed = 0, full = 0;
    for (const auto& w : t.warnings) reported += w.code == "foot_near_model";
    for (const auto& P : t.pillars) {
        if (P.on_model || P.merged) continue;
        // The shaft keeps the gap, and so does the foot: never into the model.
        CHECK(shaftGap(tree, P) >= tc.clearance - 1e-6);
        const double gap = footGapOf(tree, P, tc, t.raft_top);
        CHECK(gap >= tc.clearance - 1e-6);
        // On the plate the foot keeps the wider gap, unless it is one of the
        // reported ones with no room anywhere.
        if (reported == 0) CHECK(gap >= tc.foot_clearance - 1e-6);
        REQUIRE(P.base_diameter > 0);
        CHECK(P.base_diameter >= P.diameter - 1e-9);
        CHECK(P.base_diameter <= tc.base_diameter + 1e-9);
        narrowed += P.base_diameter < tc.base_diameter - 1e-6;
        full += P.base_diameter > tc.base_diameter - 1e-6;
    }
    // Beside the wall the feet are narrower; out under the shelf's far edge
    // they have their full width.
    CHECK(narrowed > 0);
    CHECK(full > 0);
    // Model and supports together: nothing floats, and the model's own
    // outline is not grown by a foot (the two only meet at the tips).
    CHECK(validateSupported(m, t.mesh(tc), cfg.layer_height, cfg.link_grow).floating.empty());
}

namespace {

// How far to the side the model is from a head that stands on the plate,
// within the first half millimetre above it and away from its own tip: beyond
// the head's surface. 1e9 with nothing beside it.
double plateHeadSideGap(const AabbTree& tree, const Head& h) {
    const Vec3 d = normalized(h.dir);
    const double down = std::max(-d.z, 1e-6), slant = std::sqrt(std::max(0.0, 1 - down * down));
    const double r_tip = h.spec.tip_diameter / 2, r_back = h.spec.shaft_diameter / 2;
    Vec3 front = h.contact + d * (r_tip - h.spec.penetration);
    if (front.z < r_tip) front = front - d * ((r_tip - front.z) / down);
    Vec3 end = front;
    double r_end = r_tip;
    if (front.z > r_back * slant) {
        end = front + d * ((front.z - r_back * slant) / down);
        r_end = r_back;
    }
    double gap = 1e9;
    auto look = [&](const Vec3& q, double r) {
        for (int k = 0; k < 32; ++k) {
            const double a = 2 * kPi * k / 32;
            const auto hit = tree.raycast(q, {std::cos(a), std::sin(a), 0}, r + 1.0);
            if (hit) gap = std::min(gap, distance(q, hit->point) - r);
        }
    };
    for (double z = 0.02; z <= std::min(end.z, 0.5); z += 0.05) look({end.x, end.y, z}, r_end);
    const double len = distance(front, end);
    for (double t = len; t >= 0.25; t -= 0.05) {
        const Vec3 q = front + d * t;
        if (q.z > 0.5) break;
        look(q, r_tip + (r_end - r_tip) * (len > 0 ? t / len : 1.0));
    }
    return gap;
}

}  // namespace

TEST_CASE("on the plate, a low tip's head keeps clear of the wall beside it", "[tree]") {
    // A block on the plate with a shelf 1.2 mm up that sticks out only
    // 1.5 mm: its tips are so low that their heads stand on the plate
    // themselves, right beside the block's wall.
    TriangleMesh m = makeBox({0, 0, 0}, {30, 8, 10});
    m.append(makeBox({4, -1.5, 1.2}, {26, 0.5, 4}));
    placeOnPlate(m, {0, 0, 0}, 0.0);
    SupportConfig cfg;
    cfg.layer_height = 0.05;
    cfg.on_plate = true;
    cfg.self_supported_reach = 0.3;  // so that a shelf this short gets tips at all
    const auto pts = generateSupportPoints(m, cfg).points;
    REQUIRE_FALSE(pts.empty());
    const AabbTree tree(m);
    auto build = [&](double foot_clearance) {
        TreeConfig tc;
        tc.raft = RaftStyle::None;
        tc.foot_clearance = foot_clearance;
        return buildSupportTree(m, pts, tc, 0.0);
    };
    const SupportTree t = build(TreeConfig{}.foot_clearance);
    std::size_t standing = 0, reported = 0;
    for (const auto& w : t.warnings) reported += w.code == "foot_near_model";
    for (const Head& h : t.heads) {
        if (!h.on_plate) continue;
        ++standing;
        // Never into the model, and its base no wider than the usual shaft.
        const double gap = plateHeadSideGap(tree, h);
        CHECK(gap >= 0);
        CHECK(h.spec.shaft_diameter >= h.spec.tip_diameter - 1e-9);
    }
    REQUIRE(standing > 0);
    CHECK(t.dropped_points == 0);
    // Each one keeps the wider gap, or is one of those reported.
    std::size_t close = 0;
    for (const Head& h : t.heads) close += h.on_plate && plateHeadSideGap(tree, h) < TreeConfig{}.foot_clearance - 1e-6;
    CHECK(close <= reported);
    // The rule is what does it: with only the ordinary gap asked for, more of
    // them stand nearer the wall.
    const SupportTree u = build(TreeConfig{}.clearance);
    std::size_t close_before = 0;
    for (const Head& h : u.heads) close_before += h.on_plate && plateHeadSideGap(tree, h) < TreeConfig{}.foot_clearance - 1e-6;
    CHECK(close_before > close);
    TreeConfig none;
    none.raft = RaftStyle::None;
    CHECK(validateSupported(m, t.mesh(none), cfg.layer_height, cfg.link_grow).floating.empty());
}

TEST_CASE("with a low lift, a foot on the raft keeps the gap to a low part of the model", "[tree]") {
    // A step 1.5 mm above the plate with a shelf above it: supports under the
    // shelf stand beside the step, whose bottom is level with their feet.
    TriangleMesh m = makeBox({0, 0, 0}, {30, 8, 12});
    m.append(makeBox({8, -6, 5}, {22, 0.5, 8}));
    placeOnPlate(m, {0, 0, 0}, 1.5);
    SupportConfig cfg;
    cfg.layer_height = 0.05;
    const auto pts = generateSupportPoints(m, cfg).points;
    TreeConfig tc;
    const SupportTree t = buildSupportTree(m, pts, tc, PrinterProfile::saturn4Ultra16k().minRaftThickness());
    REQUIRE(t.trunks() > 0);
    const AabbTree tree(m);
    for (const auto& P : t.pillars) {
        if (P.on_model || P.merged) continue;
        CHECK(shaftGap(tree, P) >= tc.clearance - 1e-6);
        CHECK(footGapOf(tree, P, tc, t.raft_top) >= tc.clearance - 1e-6);
    }
}

TEST_CASE("a pillar's shaft keeps its gap to a thin wall beside it", "[tree]") {
    // A plate with a thin fin hanging under it: a wall that four rays around
    // a shaft can pass on either side of.
    TriangleMesh m = makeBox({0, 0, 10}, {30, 30, 12});
    m.append(makeBox({14.8, 0, 2}, {15.2, 30, 10.2}));
    const Built b = build(m);
    CHECK(b.tree.dropped_points == 0);
    const AabbTree tree(b.model);
    TreeConfig tc;
    for (const auto& P : b.tree.pillars)
        if (!P.on_model) CHECK(shaftGap(tree, P) >= tc.clearance - 1e-6);
}

TEST_CASE("a pillar that takes on more tips keeps its gap to the wall beside it", "[tree]") {
    // A hollow post closed at the top and open below, as on a dish rack's
    // legs, with three tips in a row under its ceiling 0.82 mm from a wall: a
    // shaft there keeps 0.22 mm. A pillar grows 0.1 mm for each tip it takes
    // on; taking on both others, it stood 0.12 mm from the wall, under its
    // gap, and in the print the two were one.
    TriangleMesh m = makeBox({0, 0, 8}, {11, 9, 9.5});            // the post's top
    m.append(makeBox({0, 0, 0}, {1.3, 9, 8.2}));                  // its walls
    m.append(makeBox({9.7, 0, 0}, {11, 9, 8.2}));
    m.append(makeBox({1.2, 0, 0}, {9.8, 1.3, 8.2}));
    m.append(makeBox({1.2, 7.7, 0}, {9.8, 9, 8.2}));
    placeOnPlate(m, {0, 0, 0}, 10.0);
    const BBox3 box = m.bbox();
    const double wall = box.min.x + 1.3, ceiling = box.min.z + 8;
    auto tip = [&](double y) {
        SupportPoint p;
        p.pos = {wall + 0.82, y, ceiling};
        p.normal = {0, 0, -1};
        p.tip_diameter = 0.6;
        return p;
    };
    const TreeConfig tc;
    const SupportTree t = buildSupportTree(m, {tip(0), tip(1.5), tip(-1.5)}, tc, 0.4);
    CHECK(t.dropped_points == 0);
    CHECK(t.heads.size() == 3);
    const AabbTree tree(m);
    std::size_t shared = 0;
    for (const auto& P : t.pillars) {
        CHECK_FALSE(P.on_model);
        CHECK(shaftGap(tree, P) >= tc.clearance - 1e-6);
        CHECK(footGapOf(tree, P, tc, t.raft_top) >= tc.clearance - 1e-6);
        shared += P.tips > 1;
    }
    CHECK(shared > 0);  // where it keeps its gap, a pillar still takes on another tip
}

TEST_CASE("a ceiling the raft can't be reached from is held from the model below", "[tree]") {
    // Inside the cap the floor is 26 mm under the ceiling: every tip there
    // gets a support that stands on the floor, and none is left out.
    const Built b = build(sidewaysCap());
    CHECK(b.tree.dropped_points == 0);
    CHECK(b.tree.heads.size() == b.points.size());
    CHECK(b.check.floating.empty());
    const AabbTree tree(b.model);
    TreeConfig tc;
    std::size_t standing = 0, tall = 0;
    for (const auto& P : b.tree.pillars) {
        if (!P.on_model) continue;
        ++standing;
        tall += P.top - P.anchor_contact.z > 20;
        // The foot holds what the tip holds: as wide a contact.
        REQUIRE(P.heads.size() == 1);
        CHECK(P.foot_tip >= b.tree.heads[P.heads[0]].spec.tip_diameter - 1e-9);
        CHECK(P.foot_tip >= 0.4 - 1e-9);
        // It stands on a face it can sit on, and its shaft keeps the gap to the model.
        CHECK(P.anchor_normal.z >= std::cos(deg2rad(tc.max_anchor_slope_deg)) - 1e-9);
        CHECK(shaftGap(tree, P) >= tc.clearance - 1e-6);
    }
    CHECK(standing > 0);
    CHECK(tall > 0);
    // Tall ones are braced with each other, as those on the raft are.
    std::size_t braced = 0;
    for (const auto& r : b.tree.braces)
        for (const auto& P : b.tree.pillars)
            if (P.on_model && distance(r.a.xy(), P.xy) < 1e-6) {
                ++braced;
                break;
            }
    CHECK(braced > 0);
    // Nothing is left for the check of dropped tips to find.
    std::vector<SupportPoint> built, dropped;
    splitByTree(b.tree, b.points, built, dropped);
    CHECK(dropped.empty());
}

TEST_CASE("two tips whose supports would stand on one spot of the model share a support and a foot for both", "[tree]") {
    // A floor and, 6 mm above it, a ceiling, joined by a wall at one end: a tip under the ceiling has no way
    // to the raft, so its support stands on the floor.
    TriangleMesh m = makeBox({-20, -20, 0}, {20, 20, 2});
    m.append(makeBox({-20, -20, 8}, {20, 20, 10}));
    m.append(makeBox({-20, -20, 2}, {-18, 20, 8}));
    placeOnPlate(m, {0, 0, 0}, 5.0);  // (already centred: only lifted)
    auto tip = [](double x, double y, double d = 0.4) {
        SupportPoint p;
        p.pos = {x, y, 13.0};  // the ceiling's underside
        p.normal = {0, 0, -1};
        p.tip_diameter = d;
        return p;
    };
    const TreeConfig tc;
    auto onModel = [](const SupportTree& t) {
        std::vector<const Pillar*> v;
        for (const Pillar& P : t.pillars)
            if (P.on_model) v.push_back(&P);
        return v;
    };
    // Two tips 0.3 mm apart and one 6 mm away.
    {
        const std::vector<SupportPoint> pts{tip(0, 0), tip(0.3, 0), tip(6, 0)};
        const SupportTree t = buildSupportTree(m, pts, tc, 0.4);
        CHECK(t.dropped_points == 0);
        REQUIRE(t.heads.size() == 3);
        const auto standing = onModel(t);
        REQUIRE(standing.size() == 2);  // not three
        const Pillar& shared = standing[0]->heads.size() == 2 ? *standing[0] : *standing[1];
        const Pillar& alone = standing[0]->heads.size() == 2 ? *standing[1] : *standing[0];
        REQUIRE(shared.heads.size() == 2);
        CHECK(shared.tips == 2);
        // As much contact as its two 0.4 mm tips have together: 0.4 × √2.
        CHECK(shared.foot_tip == Approx(0.4 * std::sqrt(2.0)));
        CHECK(alone.heads.size() == 1);
        CHECK(alone.foot_tip == Approx(0.4));
        CHECK(distance(shared.anchor_contact, alone.anchor_contact) > 5);
        // Both tips are tied to that one foot, and the print holds together.
        std::vector<SupportPoint> from_raft;
        std::vector<TiedTip> tied;
        splitByFooting(t, pts, from_raft, tied);
        CHECK(from_raft.empty());
        REQUIRE(tied.size() == 3);
        std::size_t on_shared = 0;
        for (const TiedTip& x : tied) on_shared += distance(x.foot, shared.anchor_contact) < 1e-9;
        CHECK(on_shared == 2);
        // (Only the floor itself starts in mid-air: it was given no tips here. No piece of a support does.)
        const ValidationReport v = validateSupported(m, t.mesh(tc), 0.1, 0.02);
        REQUIRE(v.floating.size() == 1);
        CHECK(v.floating[0].area == Approx(1600.0).epsilon(1e-3));
        CHECK(v.small_floating == 0);
        // One mark where there were two: one warning for the shared support, one for the other.
        std::size_t marks = 0;
        for (const Warning& w : t.warnings) marks += w.code == "anchor_on_model";
        CHECK(marks == 2);
    }
    // A bigger tip brings a bigger share: 0.4 and 0.6 mm together stand on √(0.4² + 0.6²).
    {
        const std::vector<SupportPoint> pts{tip(0, 0, 0.6), tip(0.3, 0, 0.4)};
        const SupportTree t = buildSupportTree(m, pts, tc, 0.4);
        const auto standing = onModel(t);
        REQUIRE(standing.size() == 1);
        CHECK(standing[0]->foot_tip == Approx(std::sqrt(0.4 * 0.4 + 0.6 * 0.6)));
    }
    // 1.5 mm apart they stand side by side, each on a foot of its own.
    {
        const std::vector<SupportPoint> pts{tip(0, 0), tip(1.5, 0)};
        const SupportTree t = buildSupportTree(m, pts, tc, 0.4);
        const auto standing = onModel(t);
        REQUIRE(standing.size() == 2);
        for (const Pillar* P : standing) {
            CHECK(P->heads.size() == 1);
            CHECK(P->foot_tip == Approx(0.4));
        }
        CHECK(distance(standing[0]->anchor_contact, standing[1]->anchor_contact) > 0.75);
    }
    // Seven tips on one spot: six share a support (a trunk's limit), the seventh stands by itself.
    {
        std::vector<SupportPoint> pts;
        for (int i = 0; i < 7; ++i) pts.push_back(tip(0.08 * i, 0));
        const SupportTree t = buildSupportTree(m, pts, tc, 0.4);
        CHECK(t.dropped_points == 0);
        const auto standing = onModel(t);
        std::size_t most = 0, tips = 0;
        for (const Pillar* P : standing) {
            most = std::max(most, P->heads.size());
            tips += P->heads.size();
        }
        CHECK(tips == 7);
        CHECK(most == static_cast<std::size_t>(tc.max_tips_per_trunk));
    }
}

TEST_CASE("how long a support is, for the planner: only where it stands on the model", "[tree]") {
    // A ceiling 6 mm over a floor that ends at x = 3, joined by a wall at the far end.
    TriangleMesh m = makeBox({-20, -20, 0}, {3, 20, 2});
    m.append(makeBox({-20, -20, 8}, {20, 20, 10}));
    m.append(makeBox({-20, -20, 2}, {-18, 20, 8}));
    placeOnPlate(m, {0, 0, 0}, 5.0);
    auto tip = [](double x, double y) {
        SupportPoint p;
        p.pos = {x, y, 13.0};
        p.normal = {0, 0, -1};
        p.tip_diameter = 0.4;
        return p;
    };
    const TreeConfig tc;
    // Over the floor, far from its edge: it stands on the floor. Past the edge: it reaches the raft.
    // Two 0.3 mm apart over the floor: they share a support and a foot.
    const std::vector<SupportPoint> pts{tip(-10, 0), tip(12, 0), tip(-10, 8), tip(-9.7, 8)};
    const std::vector<double> len = supportLengthsOnModel(m, pts, tc, 0.4);
    REQUIRE(len.size() == 4);
    // 6 mm from the ceiling down to the floor, and what its 0.4 mm foot gives: as 1.0 × 1.0 / 0.4 = 2.5 mm of shaft.
    CHECK(len[0] == Approx(6.0 + 2.5).margin(0.01));
    CHECK(len[1] == 0);
    // The shared foot is wider (0.4 × √2), so it gives less.
    CHECK(len[2] == Approx(6.0 + 1.0 / (0.4 * std::sqrt(2.0))).margin(0.01));
    CHECK(len[3] == Approx(len[2]));
    CHECK(supportLengthsOnModel(m, {}, tc, 0.4).empty());
}

TEST_CASE("a tip whose junction lies in another's goes down with it instead of standing on the model", "[tree]") {
    // A ceiling over a floor that ends 3 mm from the tips, with two thin walls between floor and ceiling that
    // leave a corridor 1.7 mm wide towards the floor's edge. The first tip's support walks down that corridor
    // (0.85 mm to each wall, a hair more than its 1 mm shaft and the 0.3 mm gap need) to a pillar past the
    // edge. The second tip is 0.12 mm beside the first: too near one wall to walk the corridor, and with no
    // other way to the raft.
    TriangleMesh m = makeBox({-20, -20, 0}, {3, 20, 2});           // floor
    m.append(makeBox({-20, -20, 8}, {20, 20, 10}));                // ceiling
    m.append(makeBox({-20, -20, 2}, {-18, 20, 8}));                // the wall that joins them
    m.append(makeBox({0.5, 0.85, 2}, {2.5, 1.25, 8}));             // the corridor's two walls
    m.append(makeBox({0.5, -1.25, 2}, {2.5, -0.85, 8}));
    placeOnPlate(m, {0, 0, 0}, 5.0);
    auto tip = [](double y) {
        SupportPoint p;
        p.pos = {0, y, 13.0};
        p.normal = {0, 0, -1};
        p.tip_diameter = 0.4;
        return p;
    };
    const TreeConfig tc;
    // Alone, the second tip stands on the floor: that is the case this is about.
    {
        const SupportTree t = buildSupportTree(m, {tip(0.12)}, tc, 0.4);
        REQUIRE(t.pillars.size() == 1);
        CHECK(t.pillars[0].on_model);
    }
    // After the first, it shares the first one's junction and its way down: nothing stands on the floor.
    const std::vector<SupportPoint> pts{tip(0), tip(0.12)};
    const SupportTree t = buildSupportTree(m, pts, tc, 0.4);
    CHECK(t.dropped_points == 0);
    REQUIRE(t.heads.size() == 2);
    CHECK(distance(t.heads[0].junction, t.heads[1].junction) < 0.25);
    REQUIRE(t.pillars.size() == 1);
    const Pillar& P = t.pillars[0];
    CHECK_FALSE(P.on_model);
    CHECK(P.xy.x > 3.0 + 0.5 + tc.clearance);  // past the floor's edge, with its gap
    CHECK(P.heads.size() == 2);
    CHECK(P.tips == 2);
    for (const Warning& w : t.warnings) CHECK(w.code != "anchor_on_model");
    // Both reach the raft, and no piece of the supports starts in mid-air (the floor does: it has no tips here).
    std::vector<SupportPoint> from_raft;
    std::vector<TiedTip> tied;
    splitByFooting(t, pts, from_raft, tied);
    CHECK(from_raft.size() == 2);
    CHECK(tied.empty());
    const ValidationReport v = validateSupported(m, t.mesh(tc), 0.1, 0.02);
    REQUIRE(v.floating.size() == 1);
    CHECK(v.floating[0].area > 900);
    CHECK(v.small_floating == 0);
    // A tip 0.6 mm beside the first is not in its junction: it stands on the floor as before.
    {
        const SupportTree apart = buildSupportTree(m, {tip(0), tip(-0.6)}, tc, 0.4);
        std::size_t standing = 0;
        for (const Pillar& Q : apart.pillars) standing += Q.on_model;
        CHECK(apart.heads.size() == 2);
        CHECK(standing <= 1);
    }
}

TEST_CASE("a support never stands on a steep face or brushes a wall on its way down", "[tree]") {
    // The same cap with a thin fin and a steep cone on its floor, both under
    // the ceiling: supports that would graze the fin or land on the cone's
    // flank stand a short walk away instead.
    TriangleMesh m = sidewaysCap();
    m.append(makeBox({14, 2, 1.5}, {15, 30, 20}));
    m.append(makeCone({22, 14, 1.5}, 4, {22, 14, 16}, 48));
    const Built b = build(m);
    CHECK(b.check.floating.empty());
    const AabbTree tree(b.model);
    TreeConfig tc;
    std::size_t standing = 0;
    for (const auto& P : b.tree.pillars) {
        if (!P.on_model) continue;
        ++standing;
        CHECK(P.anchor_normal.z >= std::cos(deg2rad(tc.max_anchor_slope_deg)) - 1e-9);
        CHECK(shaftGap(tree, P) >= tc.clearance - 1e-6);
    }
    CHECK(standing > 0);
    // Whatever found no spot to stand on is reported, not hidden.
    std::size_t no_route = 0;
    for (const auto& w : b.tree.warnings) no_route += w.code == "no_route";
    CHECK(no_route == b.tree.dropped_points - static_cast<std::size_t>(std::count_if(
                                                  b.tree.warnings.begin(), b.tree.warnings.end(),
                                                  [](const Warning& w) { return w.code == "head_blocked"; })));
}

TEST_CASE("with standing on the model turned off, a tip with no way down is left out and reported", "[tree]") {
    const Built b = build(sidewaysCap(), 5.0, standingUpTo(0));
    CHECK(b.tree.dropped_points > 0);
    for (const auto& P : b.tree.pillars) CHECK_FALSE(P.on_model);
    // A limit on the drop keeps short stands only.
    const Built c = build(sidewaysCap(), 5.0, standingUpTo(10));
    CHECK(c.tree.dropped_points > 0);
    for (const auto& P : c.tree.pillars)
        if (P.on_model) CHECK(P.top - P.anchor_contact.z <= 10 + 1e-9);
}

TEST_CASE("where no head fits, a short column from the model just below holds the tip", "[tree]") {
    // A small block 0.6 mm above the middle of a slab, like a thread's turn
    // above the one before: a head is longer than the gap.
    TriangleMesh m = makeBox({0, 0, 0}, {20, 20, 2});
    m.append(makeBox({9, 9, 2.6}, {11, 11, 4.6}));
    placeOnPlate(m, {0, 0, 0}, 5.0);
    SupportConfig cfg;
    cfg.layer_height = 0.05;
    const auto pts = generateSupportPoints(m, cfg).points;
    std::size_t under_block = 0;
    for (const auto& p : pts) under_block += p.pos.z > 7.5;
    REQUIRE(under_block > 0);
    const double raft = PrinterProfile::saturn4Ultra16k().minRaftThickness();
    TreeConfig tc;
    const SupportTree t = buildSupportTree(m, pts, tc, raft);
    CHECK(t.dropped_points == 0);
    CHECK(t.heads.size() == pts.size());
    REQUIRE(t.stubs.size() == under_block);
    for (const Rod& r : t.stubs) {
        // Straight up, from inside the slab to inside the block, as wide as its tip.
        CHECK(distance(r.a.xy(), r.b.xy()) < 1e-9);
        CHECK(r.a.z > 7.6);
        CHECK(r.b.z < 7.0);
        CHECK(r.diameter >= 0.2 - 1e-9);
    }
    const TriangleMesh sup = t.mesh(tc);
    CHECK(validateSupported(m, sup, cfg.layer_height, cfg.link_grow).floating.empty());
    // Its tips count as tied to the slab, which the slab's own tips hold.
    std::vector<SupportPoint> from_raft;
    std::vector<TiedTip> tied;
    splitByFooting(t, pts, from_raft, tied);
    CHECK(tied.size() == under_block);
    for (const auto& x : tied) CHECK(x.foot.z == Approx(7.0).margin(0.01));
    CHECK(layersShortOfRaftHold(m, cfg, from_raft, tied) == 0);

    // Turned off, the tip is left out and the block is reported as floating.
    TreeConfig none;
    none.max_stub_length = 0;
    const SupportTree u = buildSupportTree(m, pts, none, raft);
    CHECK(u.dropped_points == under_block);
    CHECK(u.stubs.empty());
    CHECK_FALSE(validateSupported(m, u.mesh(none), cfg.layer_height, cfg.link_grow).floating.empty());
}

TEST_CASE("a tip whose support stands on the print adds no hold from the raft", "[tree]") {
    // A block on supports: every layer is 400 mm², held by the tips under it.
    TriangleMesh m = makeBox({0, 0, 0}, {20, 20, 10});
    placeOnPlate(m, {0, 0, 0}, 5.0);
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    const auto pts = generateSupportPoints(m, cfg).points;
    REQUIRE(pts.size() > 4);
    // None tied: nothing to report.
    CHECK(layersShortOfRaftHold(m, cfg, pts, {}) == 0);
    // Were they all standing on the print, nothing would hold it on the raft:
    // every layer is short (the plan, counting them, had enough).
    std::vector<TiedTip> all;
    for (const auto& p : pts) all.push_back({p, p.pos});
    CHECK(layersShortOfRaftHold(m, cfg, {}, all) == 100);
    // With a couple of them tied the rest still hold it.
    std::vector<SupportPoint> most(pts.begin() + 2, pts.end());
    const std::vector<TiedTip> two{{pts[0], pts[0].pos}, {pts[1], pts[1].pos}};
    double hold = 0;
    for (const auto& p : most) hold += cfg.capacity.capacity(p.tip_diameter);
    REQUIRE(hold >= 400);
    CHECK(layersShortOfRaftHold(m, cfg, most, two) == 0);
}

TEST_CASE("a piece held only from the model below is held by what holds the model", "[tree]") {
    // A small block floating 6 mm above the middle of a wide slab, too far in
    // for a route out: its supports stand on the slab.
    TriangleMesh m = makeBox({0, 0, 0}, {60, 60, 4});
    m.append(makeBox({25, 25, 10}, {35, 35, 12}));
    placeOnPlate(m, {0, 0, 0}, 5.0);
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    const auto pts = generateSupportPoints(m, cfg).points;
    TreeConfig tc;
    const SupportTree tree = buildSupportTree(m, pts, tc, PrinterProfile::saturn4Ultra16k().minRaftThickness());
    REQUIRE(tree.dropped_points == 0);
    std::vector<SupportPoint> from_raft;
    std::vector<TiedTip> tied;
    splitByFooting(tree, pts, from_raft, tied);
    CHECK(from_raft.size() + tied.size() == tree.heads.size());
    std::size_t standing = 0;
    for (const auto& P : tree.pillars) standing += P.on_model;
    REQUIRE(standing > 0);
    CHECK(tied.size() == standing);
    for (const auto& t : tied) {
        CHECK(t.tip.pos.z > 14.5);             // under the block
        CHECK(t.foot.z == Approx(9).margin(0.01));  // on top of the slab
    }
    // The block hangs from the slab, and the slab's own tips hold both.
    CHECK(layersShortOfRaftHold(m, cfg, from_raft, tied) == 0);
    // Were its supports standing on nothing that is held, the block's 20
    // layers would have no hold at all.
    std::vector<TiedTip> adrift = tied;
    for (auto& t : adrift) t.foot = {t.foot.x, t.foot.y, 1.0};
    CHECK(layersShortOfRaftHold(m, cfg, from_raft, adrift) == 20);
}

TEST_CASE("tips the tree drops are checked: what only they held is reported, and where", "[tree]") {
    const Built b = build(sidewaysCap(), 5.0, standingUpTo(10));
    REQUIRE(b.tree.dropped_points > 0);
    std::vector<SupportPoint> built, dropped;
    splitByTree(b.tree, b.points, built, dropped);
    CHECK(built.size() == b.tree.heads.size());
    CHECK(dropped.size() == b.tree.dropped_points);
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    const DropCheck dc = checkDroppedTips(b.model, cfg, built, dropped);
    CHECK(dc.any());
    CHECK(dc.samples > 0);
    CHECK(dc.tips > 0);
    CHECK(dc.tips <= dropped.size());
    REQUIRE(dc.at.size() == dc.tips);
    // They were on the ceiling inside the cap, away from its opening.
    const BBox3 box = b.model.bbox();
    for (const Vec3& p : dc.at) {
        CHECK(p.z == Approx(box.max.z - 2).margin(0.2));
        CHECK(p.x > box.min.x + 2);
        CHECK(p.x < box.max.x - 2);
        CHECK(p.y < box.max.y - 5);
    }
    for (size_t i = 1; i < dc.at.size(); ++i) CHECK(dc.at[i - 1].z <= dc.at[i].z);
}

TEST_CASE("a dropped tip whose spot other tips still hold is not counted", "[tree]") {
    const Built b = build(makeBox({0, 0, 0}, {20, 20, 2}));
    REQUIRE(b.tree.dropped_points == 0);
    REQUIRE_FALSE(b.points.empty());
    // A second tip right next to a built one, "dropped": everything it covered
    // the built tips cover too, and the plan had hold to spare without it.
    SupportPoint extra = b.points.front();
    extra.pos.x += 0.2;
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    const DropCheck dc = checkDroppedTips(b.model, cfg, b.points, {extra});
    CHECK_FALSE(dc.any());
    CHECK(dc.tips == 0);
    CHECK(dc.at.empty());
    // Nothing dropped: nothing to check.
    CHECK_FALSE(checkDroppedTips(b.model, cfg, b.points, {}).any());
}

TEST_CASE("on the plate, tips just above it stand on it and nothing reaches below it", "[tree]") {
    // A block flat on the plate with ledges sticking out low on one side,
    // like stubs on a bar: their undersides 1 and 2 mm up are closer to the
    // plate than a head and its joint are long, and one 0.15 mm up is
    // closer than its tip is wide.
    TriangleMesh m = makeBox({0, 0, 0}, {30, 6, 8});
    m.append(makeBox({2, -5, 1}, {7, 0.5, 4}));
    m.append(makeBox({12, -5, 2}, {17, 0.5, 4}));
    m.append(makeBox({22, -5, 0.15}, {27, 0.5, 4}));
    placeOnPlate(m, {0, 0, 0}, 0.0);
    SupportConfig cfg;
    cfg.layer_height = 0.05;
    cfg.on_plate = true;
    const auto pts = generateSupportPoints(m, cfg).points;
    TreeConfig tc;
    tc.raft = RaftStyle::None;
    const SupportTree t = buildSupportTree(m, pts, tc, 0.0);
    REQUIRE_FALSE(t.heads.empty());
    std::size_t low = 0;
    for (const auto& h : t.heads) low += h.contact.z < 2.5;
    REQUIRE(low > 0);  // tips under the ledges
    CHECK(t.dropped_points == 0);
    const TriangleMesh s = t.mesh(tc);
    CHECK(s.bbox().min.z >= -1e-9);
    // Held from the plate up: nothing floats.
    const ValidationReport v = validateSupported(m, s, cfg.layer_height, cfg.link_grow);
    CHECK(v.floating.empty());
}

namespace {

// A square tube 1.7 mm wide inside, open at the bottom, under a cap: its
// ceiling is at z 12. A shaft needs its radius and the gap (0.3 mm) to the
// walls: 0.9 mm for a 0.6 mm tip's 1.2 mm shaft, 0.8 mm for a 0.4 mm tip's.
TriangleMesh tube() {
    const double w = 0.85;
    TriangleMesh m = makeBox({-5, -5, 12}, {5, 5, 14});  // the cap
    m.append(makeBox({-5, -5, 5}, {-w, 5, 12}));
    m.append(makeBox({w, -5, 5}, {5, 5, 12}));
    m.append(makeBox({-w, -5, 5}, {w, -w, 12}));
    m.append(makeBox({-w, w, 5}, {w, 5, 12}));
    return m;
}

SupportPoint ceilingTip(double x, double d) {
    SupportPoint p;
    p.pos = {x, 0, 12};
    p.normal = {0, 0, -1};
    p.tip_diameter = d;
    return p;
}

}  // namespace

TEST_CASE("a tip whose planned head has no way down is built smaller before it is dropped", "[tree]") {
    const TriangleMesh m = tube();
    const double raft = PrinterProfile::saturn4Ultra16k().minRaftThickness();
    // A 0.6 mm tip in the middle of the tube's ceiling: its shaft would touch the walls, a 0.4 mm one's does not.
    const SupportTree t = buildSupportTree(m, {ceilingTip(0, 0.6)}, TreeConfig{}, raft);
    CHECK(t.dropped_points == 0);
    CHECK(t.smaller_heads == 1);
    CHECK(t.moved_heads == 0);
    REQUIRE(t.heads.size() == 1);
    CHECK(t.heads[0].spec.tip_diameter == Approx(0.4));
    CHECK(t.heads[0].smaller);
    CHECK(t.heads[0].moved == 0);
    // At its own size where it fits, nothing changes.
    const SupportTree u = buildSupportTree(m, {ceilingTip(0, 0.4)}, TreeConfig{}, raft);
    CHECK(u.dropped_points == 0);
    CHECK(u.smaller_heads + u.moved_heads == 0);
    REQUIRE(u.heads.size() == 1);
    CHECK_FALSE(u.heads[0].smaller);
}

TEST_CASE("a tip with no way down at any size is moved a little across the same face before it is dropped", "[tree]") {
    // A ceiling at z 12 over a wall (x below -0.35) with a thin fin hanging 3 mm from it (x 0.1 to 0.3): a tip
    // between the two has 0.45 mm of room, too little for any shaft, and the fin keeps a head from leaning out.
    // Past the fin the ceiling is open.
    TriangleMesh m = makeBox({-5, -5, 12}, {5, 5, 14});
    m.append(makeBox({-5, -5, 5}, {-0.35, 5, 12}));
    m.append(makeBox({0.1, -5, 9}, {0.3, 5, 12}));
    const double raft = PrinterProfile::saturn4Ultra16k().minRaftThickness();
    const SupportTree t = buildSupportTree(m, {ceilingTip(-0.12, 0.4)}, TreeConfig{}, raft);
    CHECK(t.dropped_points == 0);
    CHECK(t.moved_heads == 1);
    CHECK(t.smaller_heads == 0);  // moved, it keeps its size
    REQUIRE(t.heads.size() == 1);
    const Head& h = t.heads[0];
    CHECK(h.moved == Approx(0.5).margin(1e-6));      // the nearest ring tried first
    CHECK(h.contact.z == Approx(12).margin(1e-6));   // on the same ceiling
    CHECK(h.contact.x > 0.3);                        // past the fin
    CHECK(h.spec.tip_diameter == Approx(0.4));
    CHECK(h.point == 0);
}

TEST_CASE("a ball where one of the same size already is is drawn once", "[tree]") {
    const Built b = build(makeBox({0, 0, 0}, {20, 20, 2}));
    // Each pillar that starts at its head's junction has its top ball there,
    // the same ball as the head's joint: one north pole at that junction.
    std::size_t shared = 0;
    for (const auto& P : b.tree.pillars) {
        const Vec3 top{P.xy.x, P.xy.y, P.top};
        bool on_joint = false;
        for (const auto& h : b.tree.heads)
            on_joint = on_joint || (!h.stub && !h.on_plate && distance(pinheadJunction(h.contact, h.dir, h.spec), top) == 0 &&
                                    h.spec.shaft_diameter == P.diameter);
        if (!on_joint) continue;
        ++shared;
        const Vec3 pole = top + Vec3{0, 0, P.diameter / 2};
        CHECK(std::count_if(b.supports.vertices.begin(), b.supports.vertices.end(),
                            [&](const Vec3& v) { return v.x == pole.x && v.y == pole.y && v.z == pole.z; }) == 1);
    }
    CHECK(shared > 0);
}

TEST_CASE("the gap down where the bottom layers print widens with their light", "[tree][plate]") {
    // The width that fuses grows with the log of the light: 27.5 s bottom layers over 1.5 s ones.
    CHECK(bottomLayerGap(0.30, 27.5 / 1.5) == Approx(0.70).margin(0.005));
    CHECK(bottomLayerGap(0.30, 1.0) == Approx(0.30));  // no more light, no more gap
    CHECK(bottomLayerGap(0.30, 0.0) == Approx(0.30));  // not known
    CHECK(bottomLayerGap(0.30, 9.0) == Approx(0.60));  // one more contrast's worth: twice the gap
    // A foot on the plate (no raft) beside a wall keeps it.
    const TriangleMesh wall = makeBox({-5, -5, 0}, {0, 5, 10});
    TriangleMesh m = wall;
    m.append(makeBox({0, -5, 9}, {6, 5, 10}));  // a shelf over the plate, held from below
    SupportPoint p;
    p.pos = {1.6, 0, 9};
    p.normal = {0, 0, -1};
    p.tip_diameter = 0.4;
    TreeConfig tc;
    tc.raft = RaftStyle::None;
    tc.foot_clearance = bottomLayerGap(tc.clearance, 27.5 / 1.5);
    const SupportTree t = buildSupportTree(m, {p}, tc, 0.0);
    REQUIRE(t.pillars.size() == 1);
    const Pillar& P = t.pillars[0];
    const double foot = (P.base_diameter > 0 ? P.base_diameter : tc.base_diameter) / 2;
    CHECK(P.xy.x - foot >= tc.foot_clearance - 0.02);
}


namespace {

// A wall with shelves one over another, `pitch` apart, the lowest `first` above the lift, and a ledge one pitch
// under the lowest so that every shelf has one below it. Two tips under each shelf's free end: each head finds
// its way down beside the shelf below, all of them to one line, as on a rack's stacked floors. Six tips under
// the wall's foot hold it.
struct Rack {
    TriangleMesh mesh;
    std::vector<SupportPoint> tips;
};
Rack rack(int shelves, double first, double pitch) {
    const double lift = 5.0;
    Rack r;
    r.mesh = makeBox({0, 0, lift}, {2, 10, lift + first + (shelves - 1) * pitch + 3});
    const auto tip = [&](double x, double y, double z) {
        SupportPoint p;
        p.pos = {x, y, z};
        p.normal = {0, 0, -1};
        p.tip_diameter = 0.4;
        r.tips.push_back(p);
    };
    for (const double x : {0.5, 1.5})
        for (const double y : {1.0, 5.0, 9.0}) tip(x, y, lift);
    r.mesh.append(makeBox({2, 0, lift + first - pitch + 3}, {5, 10, lift + first - pitch + 4.5}));
    for (int i = 0; i < shelves; ++i) {
        const double z = lift + first + i * pitch;
        r.mesh.append(makeBox({2, 0, z}, {5, 10, z + 1.5}));
        for (const double y : {4.6, 5.4}) tip(4.4, y, z);
    }
    return r;
}

SupportTree buildRack(const Rack& r, double fold_min_drop = TreeConfig{}.fold_min_drop, bool merge = true) {
    TreeConfig tc;
    tc.fold_min_drop = fold_min_drop;
    tc.merge_pillars = merge;
    return buildSupportTree(r.mesh, r.tips, tc, PrinterProfile::saturn4Ultra16k().minRaftThickness());
}

// Raft pillars standing in one another's column: middles closer than a pixel.
std::size_t sameSpot(const SupportTree& t) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < t.pillars.size(); ++i)
        for (std::size_t j = i + 1; j < t.pillars.size(); ++j)
            n += !t.pillars[i].on_model && !t.pillars[j].on_model && distance(t.pillars[i].xy, t.pillars[j].xy) < 0.01;
    return n;
}

double slicedVolume(const TriangleMesh& m) {
    const LayerStack ls = sliceModel(m, 0.05);
    double a = 0;
    for (const Paths& s : ls.slices) a += std::abs(area(s));
    return a * 0.05;
}

bool sameHeads(const SupportTree& a, const SupportTree& b) {
    if (a.heads.size() != b.heads.size() || a.bridges.size() != b.bridges.size()) return false;
    for (std::size_t i = 0; i < a.heads.size(); ++i)
        if (a.heads[i].point != b.heads[i].point || norm(a.heads[i].contact - b.heads[i].contact) > 0 ||
            norm(a.heads[i].junction - b.heads[i].junction) > 0)
            return false;
    for (std::size_t i = 0; i < a.bridges.size(); ++i)
        if (norm(a.bridges[i].a - b.bridges[i].a) > 0 || norm(a.bridges[i].b - b.bridges[i].b) > 0) return false;
    return true;
}

}  // namespace

TEST_CASE("stacked floors over 70 mm: a pillar in a longer one's column is drawn as that column", "[tree][fold]") {
    // Three shelves 30 mm apart, the top one 85 mm up: the middle shelf's support stands where the top one's
    // column goes down.
    const Rack r = rack(3, 20, 30);
    const SupportTree apart = buildRack(r, 1e9), one = buildRack(r);
    REQUIRE(sameSpot(apart) >= 1);
    CHECK(one.folded == sameSpot(apart));
    CHECK(sameSpot(one) == 0);
    // What the heads chose is as it was.
    CHECK(sameHeads(one, apart));
    CHECK(one.dropped_points == apart.dropped_points);
    std::size_t joints = 0;
    for (const Pillar& P : one.pillars) {
        if (!P.on_model && !P.merged) CHECK(P.tips <= TreeConfig{}.max_tips_per_trunk);
        joints += P.joints.size();
        // Nothing starts just below where a pillar joins it: no brace end, no branch.
        for (const double j : P.joints) {
            for (const Rod& b : one.braces)
                for (const Vec3& e : {b.a, b.b})
                    if (distance(e.xy(), P.xy) < 0.01) CHECK_FALSE((e.z > j - TreeConfig{}.flex_zone && e.z <= j));
            for (const Rod& b : one.branches)
                if (distance(b.a.xy(), P.xy) < 0.01) CHECK(b.a.z <= j - TreeConfig{}.flex_zone + 1e-9);
        }
    }
    CHECK(joints == one.folded);
    // Branching then has fewer pillars to join: no more resin than before.
    const TreeConfig tc;
    const TriangleMesh m_one = one.mesh(tc), m_apart = apart.mesh(tc);
    CAPTURE(slicedVolume(m_one), slicedVolume(m_apart));
    CHECK(slicedVolume(m_one) <= slicedVolume(m_apart) * 1.002);
    // Folded alone (no branching after it), it is the same supports in the print, drawn once.
    {
        const SupportTree a = buildRack(r, 1e9, false), o = buildRack(r, TreeConfig{}.fold_min_drop, false);
        REQUIRE(o.folded >= 1);
        const TriangleMesh ma = a.mesh(tc), mo = o.mesh(tc);
        CHECK(mo.volume() < ma.volume());
        CAPTURE(slicedVolume(mo), slicedVolume(ma));
        CHECK(std::abs(slicedVolume(mo) - slicedVolume(ma)) <= 0.002 * slicedVolume(ma));
    }
    const ValidationReport v_one = validateSupported(r.mesh, m_one, 0.1, SupportConfig{}.link_grow);
    const ValidationReport v_apart = validateSupported(r.mesh, m_apart, 0.1, SupportConfig{}.link_grow);
    CHECK(v_one.floating.size() == v_apart.floating.size());
    CHECK(v_one.floating.empty());
    CHECK(v_one.first_layer_islands == 1);
}

TEST_CASE("stacked floors on a part under 70 mm keep their supports as they were", "[tree][fold]") {
    // The longest column is 50 mm: nothing is folded, and every pillar, rod and triangle is the same.
    const Rack r = rack(3, 15, 18);
    const SupportTree apart = buildRack(r, 1e9), one = buildRack(r);
    REQUIRE(sameSpot(apart) >= 1);
    CHECK(one.folded == 0);
    REQUIRE(one.pillars.size() == apart.pillars.size());
    for (std::size_t i = 0; i < one.pillars.size(); ++i) {
        const Pillar &a = one.pillars[i], &b = apart.pillars[i];
        CHECK((a.xy.x == b.xy.x && a.xy.y == b.xy.y && a.top == b.top && a.bottom == b.bottom &&
               a.diameter == b.diameter && a.tips == b.tips && a.merged == b.merged && a.heads == b.heads));
        CHECK(a.joints.empty());
    }
    const auto same_rods = [](const std::vector<Rod>& x, const std::vector<Rod>& y) {
        if (x.size() != y.size()) return false;
        for (std::size_t i = 0; i < x.size(); ++i)
            if (norm(x[i].a - y[i].a) > 0 || norm(x[i].b - y[i].b) > 0 || x[i].diameter != y[i].diameter) return false;
        return true;
    };
    CHECK(same_rods(one.braces, apart.braces));
    CHECK(same_rods(one.branches, apart.branches));
    CHECK(same_rods(one.raft_links, apart.raft_links));
    const TreeConfig tc;
    const TriangleMesh m_one = one.mesh(tc), m_apart = apart.mesh(tc);
    CHECK(m_one.vertices == m_apart.vertices);
    CHECK(m_one.faces == m_apart.faces);
}

TEST_CASE("a column carries no more tips than a trunk may", "[tree][fold]") {
    // Five shelves 20 mm apart, the supports of all five in one line, two tips each. The tallest takes the next
    // two (six tips); the last two stay columns of their own (too short to take another).
    const Rack r = rack(5, 20, 20);
    const SupportTree apart = buildRack(r, 1e9), one = buildRack(r);
    CAPTURE(sameSpot(apart), one.folded, sameSpot(one));
    REQUIRE(sameSpot(apart) == 10);  // five in one line
    CHECK(one.folded == 2);
    CHECK(sameSpot(one) == 3);
    int most = 0;
    for (const Pillar& P : one.pillars) {
        CHECK(P.tips <= TreeConfig{}.max_tips_per_trunk);
        if (!P.joints.empty()) most = std::max(most, P.tips);
    }
    CHECK(most == TreeConfig{}.max_tips_per_trunk);
}

// ---- No-tip zones (TreeConfig::zones) ----

namespace {

TreeConfig withZones(std::vector<CosmeticSpec::Exclusion> z) {
    TreeConfig tc;
    tc.zones = std::make_shared<const std::vector<CosmeticSpec::Exclusion>>(std::move(z));
    return tc;
}

}  // namespace

TEST_CASE("a support that stands on the model keeps its foot out of a zone that keeps supports off", "[tree]") {
    const Built plain = build(sidewaysCap());
    std::vector<Vec3> anchors;
    for (const auto& P : plain.tree.pillars)
        if (P.on_model) anchors.push_back(P.anchor_contact);
    REQUIRE(anchors.size() >= 3);
    std::vector<CosmeticSpec::Exclusion> zones;
    for (size_t i = 0; i < 3; ++i) zones.push_back({anchors[i], 2.5, {}, true});
    const Built b = build(sidewaysCap(), 5.0, withZones(zones));
    CHECK(b.tree.dropped_points == 0);
    size_t standing = 0;
    for (const auto& P : b.tree.pillars) {
        if (!P.on_model) continue;
        ++standing;
        for (const auto& z : zones) CHECK_FALSE(inZone(z, P.anchor_contact, P.anchor_normal));
    }
    CHECK(standing > 0);
    for (const auto& w : b.tree.warnings) CHECK(w.code != "support_in_zone");
    // A zone that does not keep supports off changes nothing for them.
    for (auto& z : zones) z.supports_too = false;
    const Built same = build(sidewaysCap(), 5.0, withZones(zones));
    CHECK(same.tree.pillars.size() == plain.tree.pillars.size());
}

TEST_CASE("with no spot outside a zone a support stands in it, and says so", "[tree]") {
    const Built plain = build(sidewaysCap());
    const BBox3 box = plain.model.bbox();
    const Built b = build(sidewaysCap(), 5.0, withZones({{box.center(), 1000.0, {}, true}}));
    CHECK(b.tree.dropped_points == 0);  // soft: the tip is still held
    size_t said = 0;
    for (const auto& w : b.tree.warnings) said += w.code == "support_in_zone";
    CHECK(said > 0);
}

TEST_CASE("a tip's contact is never moved into a zone", "[tree]") {
    // As "a tip with no way down at any size is moved a little across the same face": it goes 0.5 mm past the fin.
    TriangleMesh m = makeBox({-5, -5, 12}, {5, 5, 14});
    m.append(makeBox({-5, -5, 5}, {-0.35, 5, 12}));
    m.append(makeBox({0.1, -5, 9}, {0.3, 5, 12}));
    const double raft = PrinterProfile::saturn4Ultra16k().minRaftThickness();
    const SupportTree free = buildSupportTree(m, {ceilingTip(-0.12, 0.4)}, TreeConfig{}, raft);
    REQUIRE(free.heads.size() == 1);
    const Vec3 first = free.heads[0].contact;
    const CosmeticSpec::Exclusion zone{first, 0.3};  // where it went
    const SupportTree t = buildSupportTree(m, {ceilingTip(-0.12, 0.4)}, withZones({zone}), raft);
    if (t.heads.size() == 1) {
        CHECK(t.heads[0].moved > 0.5);  // a ring further out
        CHECK_FALSE(inZone(zone, t.heads[0].contact, {0, 0, -1}));
    } else {
        CHECK(t.dropped_points == 1);
    }
    // A tip planned inside the zone (a tip of yours) may stay and move about in it.
    const SupportTree own = buildSupportTree(m, {ceilingTip(-0.12, 0.4)}, withZones({{{0, 0, 12}, 6.0}}), raft);
    CHECK(own.heads.size() == 1);
}
