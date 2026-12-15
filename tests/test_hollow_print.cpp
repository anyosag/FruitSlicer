// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
// A hollowed, drilled part through the rest of the job: tips kept out of its
// hole and off its insides, its layers joined to its supports', the whole
// checked for islands and written to a print file.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "ProcessTemp.h"
#include "formats/GooExport.h"
#include "layers/Drain.h"
#include "layers/HollowAnalysis.h"
#include "mesh/Placement.h"
#include "mesh/Primitives.h"
#include "printer/PrinterProfile.h"
#include "raster/Rasterizer.h"
#include "support/CosmeticField.h"
#include "support/PointGenerator.h"
#include "support/SupportTree.h"
#include "support/SupportValidator.h"

using namespace fruit;
using Catch::Approx;

namespace {

double volume(const LayerStack& ls) {
    double v = 0;
    for (const Paths& s : ls.slices) v += area(s) * ls.layer_height;
    return v;
}

}  // namespace

TEST_CASE("two stacks' layers together", "[hollow]") {
    const LayerStack a = sliceModel(makeBox({0, 0, 0}, {10, 10, 2}), 0.1);
    const LayerStack b = sliceModel(makeBox({5, 0, 0}, {15, 10, 3}), 0.1);
    const LayerStack u = unionLayers(a, b);
    REQUIRE(u.size() == 30);
    CHECK(area(u.slices[5]) == Approx(150).margin(1e-6));   // overlapping where both are
    CHECK(area(u.slices[25]) == Approx(100).margin(1e-6));  // above the lower one, the other alone
    CHECK(u.sample_z[25] == Approx(2.55));
    CHECK(unionLayers(a, LayerStack{}).size() == 20);
    CHECK_THROWS_AS(unionLayers(a, sliceModel(makeBox({0, 0, 0}, {1, 1, 1}), 0.05)), std::invalid_argument);
}

TEST_CASE("a hollowed, drilled part prints: no tips in its hole, nothing floating, less resin", "[hollow]") {
    const TriangleMesh model = makeBox({0, 0, 0}, {20, 20, 20});
    Placement place;
    place.elevation = 5;
    const Transform to_printer = placementTransform(model, place);
    const TriangleMesh placed = placeModel(model, place);
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    const LayerStack solid = sliceModel(placed, cfg.layer_height);
    const HollowResult hollow = hollowInterior(solid, HollowOptions{});
    REQUIRE(hollow.cavities.size() == 1);
    const std::vector<DrainHole> holes = suggestDrainHoles(placed, to_printer, solid, hollow, 3.0);
    REQUIRE(holes.size() == 2);  // a drain hole underneath, an air hole on top
    const std::vector<PlacedHole> cut = placeHoles(holes, to_printer, solid, hollow);
    REQUIRE(cut[0].cavity == 0);
    REQUIRE(cut[1].cavity == 0);
    const auto drilled = std::make_shared<const LayerStack>(drilledLayers(solid, hollow, cut));
    REQUIRE(cavitiesDrain(*drilled, hollow) == std::vector<char>{1});

    // The drain hole opens in the middle of the underside: no tips there,
    // and none inside the part.
    const Vec3 mouth = to_printer.apply(holes[0].at);
    CHECK(mouth.z == Approx(5.0).margin(1e-6));
    CosmeticSpec spec;
    for (size_t i = 0; i < holes.size(); ++i) spec.exclusions.push_back({to_printer.apply(holes[i].at), cut[i].radius + 0.5});
    PointGenOptions opts;
    opts.cosmetic = &spec;
    opts.layers = drilled;
    const PointGenResult pts = generateSupportPoints(placed, cfg, opts);
    REQUIRE(!pts.points.empty());
    for (const SupportPoint& p : pts.points) {
        CHECK(distance(p.pos, mouth) > cut[0].radius);
        CHECK(hollow.cavityAt(solid.layerAt(p.pos.z), p.pos.xy()) == -1);
    }

    // The supports' layers and the drilled part's together: nothing floats.
    TreeConfig tc;
    const SupportTree tree = buildSupportTree(placed, pts.points, tc, PrinterProfile::saturn4Ultra16k().minRaftThickness());
    const LayerStack supports = sliceModel(tree.mesh(tc), cfg.layer_height);
    const LayerStack print = unionLayers(*drilled, supports);
    CHECK(validateLayers(print, cfg.link_grow).floating.empty());

    // Written out, the print holds the shell's resin: the cavity and the
    // holes' channels through the 2 mm floor and roof less than the solid part.
    const double removed = volume(unionLayers(solid, supports)) - volume(print);
    CHECK(removed == Approx(hollow.volume + 2 * kPi * 1.5 * 1.5 * 2.0).margin(25));
    GooHeader h;
    h.layer_height = 0.1f;
    h.print.exposure = 2.5f;
    h.print.bottom_exposure = 25.0f;
    const RasterGrid grid = RasterGrid::fromPrinter(PrinterProfile::saturn4Ultra16k());
    const std::string path = (testfiles::temp() / "fruit_hollow_print.goo").string();
    const GooExportResult written = exportGooLayers(print, &placed, h, grid, GooExportOptions{}, path);
    CHECK(written.layers == print.size());
    CHECK(written.volume_mm3 == Approx(volume(print)).epsilon(0.02));
    std::filesystem::remove(path);
}

TEST_CASE("a drained hollow's ceiling gets no tips, as a sealed one's", "[hollow]") {
    // A block with a sealed void under a flat 3 mm roof, placed 5 mm up.
    TriangleMesh model = makeBox({0, 0, 0}, {20, 20, 12});
    TriangleMesh v = makeBox({4, 4, 3}, {16, 16, 9});
    for (auto& f : v.faces) std::swap(f[1], f[2]);
    model.append(v);
    Placement place;
    place.elevation = 5;
    const Transform to_printer = placementTransform(model, place);
    const TriangleMesh placed = placeModel(model, place);
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    const LayerStack solid = sliceModel(placed, cfg.layer_height);
    const HollowResult own = closedHollows(solid);
    REQUIRE(own.cavities.size() == 1);
    auto inside = [&](const PointGenResult& r) {
        size_t n = 0;
        for (const SupportPoint& p : r.points) n += own.cavityAt(solid.layerAt(p.pos.z - 0.05), p.pos.xy()) >= 0;
        return n;
    };
    auto warned = [](const PointGenResult& r, const char* code) {
        for (const Warning& w : r.warnings)
            if (w.code == code) return true;
        return false;
    };
    // Sealed: a trap, its ceiling left alone.
    const PointGenResult sealed = generateSupportPoints(placed, cfg);
    CHECK(inside(sealed) == 0);
    CHECK(warned(sealed, "resin_trap"));
    CHECK(warned(sealed, "cavity_ceiling"));

    // Drilled, it drains; told where the hollow is, the planner still puts
    // no tip under its ceiling, and says the ceiling has to hold itself.
    const std::vector<PlacedHole> cut =
        placeHoles(suggestDrainHoles(placed, to_printer, solid, own, 3.0), to_printer, solid, own);
    PointGenOptions opts;
    opts.layers = std::make_shared<const LayerStack>(drilledLayers(solid, own, cut));
    REQUIRE(cavitiesDrain(*opts.layers, own) == std::vector<char>{1});
    const PointGenResult unknown = generateSupportPoints(placed, cfg, opts);
    CHECK(inside(unknown) > 0);  // not told: a 12 × 12 mm ceiling gets tips
    CHECK_FALSE(warned(unknown, "resin_trap"));
    opts.hollows = &own.interior;
    const PointGenResult drained = generateSupportPoints(placed, cfg, opts);
    CHECK(inside(drained) == 0);
    CHECK_FALSE(warned(drained, "resin_trap"));
    CHECK(warned(drained, "cavity_ceiling"));
    CHECK(drained.points.size() < unknown.points.size());
}

TEST_CASE("a hollowed ball leaves no specks of solid in its cavity to hold up", "[hollow]") {
    // A ball with a sealed hollow, filled and hollowed again as the Hollow
    // screen does. The polygon operations once left zero-area holes in the
    // interior: specks of solid that print as nothing, but that the planner
    // took for islands and gave tips, inside the ball.
    TriangleMesh model = makeSphere({0, 0, 15}, 15, 96);
    TriangleMesh v = makeSphere({0, 0, 15}, 13, 96);
    for (auto& f : v.faces) std::swap(f[1], f[2]);
    model.append(v);
    Placement place;
    place.elevation = 5;
    const Transform to_printer = placementTransform(model, place);
    const TriangleMesh placed = placeModel(model, place);
    SupportConfig cfg;
    cfg.layer_height = 0.05;
    const LayerStack solid = sliceModel(placed, cfg.layer_height);
    const LayerStack base = filledLayers(solid, closedHollows(solid));
    const HollowResult h = hollowInterior(base, HollowOptions{});
    REQUIRE(h.cavities.size() == 1);
    size_t specks = 0;
    for (const Paths& in : h.interior)
        for (const Path& p : in) specks += std::abs(area(p)) < 1e-4;
    CHECK(specks == 0);
    // Drilled, so it isn't a sealed trap: the planner, not told where the
    // hollow is, still finds nothing in it to hold up, its roof holding itself.
    const std::vector<PlacedHole> cut = placeHoles(suggestDrainHoles(placed, to_printer, base, h, 3.0), to_printer, base, h);
    PointGenOptions opts;
    opts.layers = std::make_shared<const LayerStack>(drilledLayers(base, h, cut));
    REQUIRE(cavitiesDrain(*opts.layers, h) == std::vector<char>{1});
    const PointGenResult pts = generateSupportPoints(placed, cfg, opts);
    for (const SupportPoint& p : pts.points)
        CHECK(h.cavityAt(opts.layers->layerAt(p.pos.z - 0.025), p.pos.xy()) == -1);
    opts.hollows = &h.interior;
    CHECK(generateSupportPoints(placed, cfg, opts).stats.cavity_samples_skipped == 0);
}

namespace {

Path square(double cx, double cy, double half) {
    return {toPoint({cx - half, cy - half}), toPoint({cx + half, cy - half}), toPoint({cx + half, cy + half}),
            toPoint({cx - half, cy + half})};
}

Path disc(double cx, double cy, double r, bool ccw = true) {
    Path p;
    for (int i = 0; i < 12; ++i) {
        const double a = (ccw ? 1 : -1) * i * 3.14159265358979 / 6;
        p.push_back(toPoint({cx + r * std::cos(a), cy + r * std::sin(a)}));
    }
    return p;
}

// A print-like stack: a block with a sealed trap, a cup open at the top, a
// cup with a pin standing in it and a hole that drains, among a field of
// small separate support columns on every layer (some beside the holes).
LayerStack printLikeStack(int columns_per_side) {
    LayerStack ls;
    ls.layer_height = 0.1;
    const int n = 60;
    for (int L = 0; L < n; ++L) {
        ls.sample_z.push_back((L + 0.5) * 0.1);
        Paths s;
        Path outer = square(20, 20, 20);
        s.push_back(outer);
        auto hole = [&](double cx, double cy, double half, int from, int to) {
            if (L < from || L > to) return;
            Path h = square(cx, cy, half);
            std::reverse(h.begin(), h.end());
            s.push_back(h);
        };
        hole(10, 10, 3, 10, 30);   // sealed: a trap
        hole(30, 10, 3, 20, 59);   // open at the top: a cup
        hole(30, 30, 4, 5, 59);    // a cup with a pin in it
        if (L >= 5) s.push_back(disc(30, 30, 1));
        hole(10, 30, 3, 0, 40);    // open to the plate (drains) and closed above
        hole(14, 30, 2.5, 41, 59); // a second layer of hollow above that one
        for (int i = 0; i < columns_per_side; ++i)
            for (int j = 0; j < columns_per_side; ++j) s.push_back(disc(45 + i * 2.0, -10 + j * 2.0 + 0.1 * (L % 5), 0.4));
        s.push_back(disc(42.5, 10, 0.4));  // beside the block's edge
        ls.slices.push_back(std::move(s));
    }
    // Columns fused with the block's flank are not separate: stand one on it.
    return ls;
}

// The report's numbers as text, each to nine figures.
std::vector<std::string> measuresOf(const HollowReport& r) {
    std::vector<std::string> out;
    for (const HollowComponent& c : r.components) {
        char b[600];
        std::snprintf(b, sizeof b,
                      "%d %d %d %.9g %.9g %.9g %.9g %.9g %.9g %d | %.9g %.9g %d %.9g %d %.9g %.9g %d %zu %.9g %.9g %.9g %d %.9g %.9g %.9g",
                      static_cast<int>(c.kind), c.first_layer, c.last_layer, c.volume, c.max_area, c.center.x, c.center.y, c.inside.x,
                      c.inside.y, c.inside_layer, c.cup.open_area, c.cup.own_area, c.cup.cups_there, c.cup.all_open, c.cup.all_cups,
                      c.cup.cured_around, c.cup.share, c.cup.share_layer, c.cup.by_layer.size(), c.cup.width, c.cup.length, c.cup.across,
                      c.cup.floor_on_plate, c.cup.wall, c.cup.wall_at.x, c.cup.wall_at.y);
        out.push_back(b);
    }
    return out;
}

bool sameRegions(const Paths& a, const Paths& b) { return a == b; }

double cpuSeconds() { return static_cast<double>(std::clock()) / CLOCKS_PER_SEC; }

}  // namespace

TEST_CASE("cups and traps among a print's support columns: the same as before columns were skipped", "[hollow]") {
    // Values from the code that clipped every hole against every outline on its neighbour layers.
    const std::vector<std::string> expected = {
        "2 10 30 75.6 36 10 10 10 10 10 | 0 0 0 0 0 0 0 -1 0 0 0 0 0 -1 0 0",
        "1 5 59 335.500484 61.000088 30 30 27.9442 32.0558 5 | 133.000088 61.000088 3 133.000088 3 1430.99991 0.0929420658 20 55 3.1927552 19.105783 3.8828125 1 6.00280762 30 40.0114",
        "1 0 59 195.1 36 10.9738596 30 10 30 0 | 72 36 2 133.000088 3 1430.99991 0.0503144685 20 60 3 12 5.99414062 1 7.00073242 9.9994 40.01035",
        "1 20 59 144 36 30 10 30 10 20 | 72 36 2 133.000088 3 1430.99991 0.0503144685 20 40 3 12 5.99414062 1 7.00073242 40.01035 10.0006"};
    const LayerStack ls = printLikeStack(24);
    const HollowReport r = analyzeHollows(ls, 0.5, 1.0, 2);
    CHECK(measuresOf(r) == expected);
    size_t trap_paths = 0, cup_paths = 0, trap_at = 0, cup_at = 0;
    double trap_area = 0, cup_area = 0, trap_w = 0, cup_w = 0;
    for (size_t L = 0; L < ls.size(); ++L) {
        trap_paths += r.trap_regions[L].size();
        cup_paths += r.cup_regions[L].size();
        trap_at += (L + 1) * r.trap_regions[L].size();
        cup_at += (L + 1) * r.cup_regions[L].size();
        trap_area += area(r.trap_regions[L]);
        cup_area += area(r.cup_regions[L]);
        trap_w += (L + 1) * area(r.trap_regions[L]);
        cup_w += (L + 1) * area(r.cup_regions[L]);
    }
    CHECK(trap_paths == 21);
    CHECK(cup_paths == 210);
    CHECK(trap_at == 441);
    CHECK(cup_at == 7080);
    CHECK(trap_area == Approx(756).margin(1e-6));
    CHECK(cup_area == Approx(6746.00484).margin(1e-6));
    CHECK(trap_w == Approx(15876).margin(1e-5));
    CHECK(cup_w == Approx(224256.16).margin(1e-4));
    // The quick form finds the same regions, whatever the threads.
    for (unsigned threads : {1u, 3u}) {
        const HollowReport q = hollowRegions(ls, 0.5, 1.0, threads);
        REQUIRE(q.trap_regions.size() == r.trap_regions.size());
        for (size_t L = 0; L < ls.size(); ++L) {
            CHECK(sameRegions(q.trap_regions[L], r.trap_regions[L]));
            CHECK(sameRegions(q.cup_regions[L], r.cup_regions[L]));
        }
    }
}

TEST_CASE("hollowRegions on a print's worth of columns", "[.][perf]") {
    const LayerStack ls = printLikeStack(60);
    double best = 1e9;
    for (int i = 0; i < 3; ++i) {
        const double t0 = cpuSeconds();
        const HollowReport r = hollowRegions(ls, 0.5, 1.0, 1);
        best = std::min(best, cpuSeconds() - t0);
        REQUIRE(!r.cup_regions.empty());
    }
    std::printf("hollowRegions, 3600 columns x 60 layers: %.3f s CPU (best of 3)\n", best);
}
