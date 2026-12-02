// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
// The parts tools: Duplicate, Arrange, Split, Merge, and the Collisions check.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "Arranging.h"
#include "Collisions.h"
#include "Document.h"
#include "PartsTools.h"
#include "mesh/AabbTree.h"
#include "mesh/ModelLoad.h"
#include "mesh/Primitives.h"
#include "ops/MeshOps.h"
#include "ops/Nest.h"
#include "support/Raft.h"

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gui;

namespace {

const fruit::PrinterProfile kPrinter = fruit::PrinterProfile::saturn4Ultra16k();

NewPart partOf(const fruit::TriangleMesh& m, const std::string& name, fruit::Vec2 at = {0, 0}) {
    fruit::Placement p;
    p.offset = at;
    return NewPart{name, "", makePartModel(fruit::prepareModel(m)), p};
}

std::shared_ptr<Document> jobOf(std::vector<NewPart> parts) {
    auto doc = std::make_shared<Document>();
    doc->name = "parts";
    doc->printer = kPrinter;
    doc->replaceParts(std::move(parts));
    doc->clearHistory();
    return doc;
}

fruit::TriangleMesh box(double x, double y, double z) { return fruit::makeBox({0, 0, 0}, {x, y, z}); }

// Footprint rectangles clear of each other by `gap`, and inside the plate.
void checkLaidOut(const Document& d, double gap) {
    const auto& ps = d.parts();
    for (std::size_t i = 0; i < ps.size(); ++i) {
        const fruit::BBox2 a = ps[i].footprintBox();
        CHECK(a.min.x >= -d.printer.build_x / 2 - 1e-6);
        CHECK(a.max.x <= d.printer.build_x / 2 + 1e-6);
        CHECK(a.min.y >= -d.printer.build_y / 2 - 1e-6);
        CHECK(a.max.y <= d.printer.build_y / 2 + 1e-6);
        CHECK(ps[i].fit().fits);
        for (std::size_t j = i + 1; j < ps.size(); ++j) CHECK_FALSE(a.overlaps(ps[j].footprintBox(), gap - 1e-6));
    }
}

// Two boxes far apart in one mesh: a part with two shells.
fruit::TriangleMesh twoShells() {
    fruit::TriangleMesh m = fruit::makeBox({0, 0, 0}, {10, 10, 10});
    m.append(fruit::makeBox({30, 0, 0}, {45, 12, 8}));
    return m;
}

}  // namespace

TEST_CASE("Duplicate: copies beside the others, nothing overlaps, undo takes them back", "[gui][parts-tools]") {
    const auto doc = jobOf({partOf(box(20, 20, 10), "bracket", {10, 5})});
    const int src = doc->selectedId();
    const int rev = doc->revision();
    const fruit::BBox2 before = doc->part().footprintBox();
    ToolReport rep;
    REQUIRE(doc->editParts([&](PartsEdit& e) { rep = duplicatePart(*doc, e, 3, kPartGap); }));
    CHECK(rep.done == 3);
    CHECK(rep.wanted == 3);
    CHECK_THAT(rep.message, ContainsSubstring("Made 3 copies"));
    REQUIRE(doc->partCount() == 4);
    CHECK(doc->revision() != rev);  // supports and layers made for the old one are out of date
    // The source did not move; its copies have their own names and the same shared mesh.
    const fruit::BBox2 after = doc->findPart(src)->footprintBox();
    CHECK(after.min.x == Approx(before.min.x));
    CHECK(after.min.y == Approx(before.min.y));
    CHECK(doc->parts()[1].name() == "bracket 2");
    CHECK(doc->parts()[3].name() == "bracket 4");
    CHECK(doc->parts()[1].shared() == doc->parts()[0].shared());
    CHECK(doc->selectedId() == doc->parts()[3].id());
    checkLaidOut(*doc, kPartGap);
    for (const Part& p : doc->parts()) CHECK(p.fit().size.x == Approx(20));
    doc->undo();
    CHECK(doc->partCount() == 1);
    CHECK(doc->revision() == rev);
    CHECK(doc->selectedId() == src);
}

TEST_CASE("Duplicate: says how many fitted when not all did", "[gui][parts-tools]") {
    // 90 x 90 mm on a 218 x 122 mm plate: one copy at most beside it.
    const auto doc = jobOf({partOf(box(90, 90, 10), "slab")});
    ToolReport rep;
    doc->editParts([&](PartsEdit& e) { rep = duplicatePart(*doc, e, 5, kPartGap); });
    CHECK(rep.wanted == 5);
    CHECK(rep.done < 5);
    CHECK(doc->partCount() == static_cast<std::size_t>(1 + rep.done));
    CHECK_THAT(rep.message, ContainsSubstring("of 5") || ContainsSubstring("No copy fitted"));
    checkLaidOut(*doc, kPartGap);

    // No room at all: nothing is made, and nothing is recorded to undo.
    const auto full = jobOf({partOf(box(200, 110, 10), "all")});
    ToolReport none;
    const bool changed = full->editParts([&](PartsEdit& e) { none = duplicatePart(*full, e, 2, kPartGap); });
    CHECK_FALSE(changed);
    CHECK(none.done == 0);
    CHECK_THAT(none.message, ContainsSubstring("No copy fitted"));
    CHECK(full->partCount() == 1);
    CHECK_FALSE(full->canUndo());
}

TEST_CASE("Duplicate: more copies are placed around several parts without touching them", "[gui][parts-tools]") {
    const auto doc = jobOf({partOf(box(30, 20, 10), "a", {-60, 10}), partOf(box(20, 40, 10), "b", {20, -10})});
    doc->select(doc->parts()[1].id());
    ToolReport rep;
    doc->editParts([&](PartsEdit& e) { rep = duplicatePart(*doc, e, 4, 5); });
    CHECK(rep.done >= 1);
    CHECK(doc->partCount() == static_cast<std::size_t>(2 + rep.done));
    checkLaidOut(*doc, 5);
    CHECK(doc->parts()[0].footprintBox().min.x == Approx(-75));  // a did not move
    CHECK(doc->parts()[1].footprintBox().min.x == Approx(10));   // nor did b
}

TEST_CASE("Arrange: every part laid out with the gap, centred, undoable", "[gui][parts-tools]") {
    std::vector<NewPart> parts;
    for (int i = 0; i < 5; ++i) parts.push_back(partOf(box(30 + 5 * i, 25, 10), "p" + std::to_string(i), {0, 0}));  // all on top of each other
    const auto doc = jobOf(std::move(parts));
    const int rev = doc->revision();
    ToolReport rep;
    REQUIRE(doc->editParts([&](PartsEdit& e) { rep = arrangeParts(*doc, e, 6); }));
    CHECK(rep.done == 5);
    CHECK_THAT(rep.message, ContainsSubstring("All 5 parts fit"));
    checkLaidOut(*doc, 6);
    // They fit as they are, so none is turned (Turn them to fit is on).
    CHECK_THAT(rep.message, !ContainsSubstring("turned"));
    for (const Part& p : doc->parts()) CHECK(p.placement().rotation_deg.z == 0);
    // Centred on the plate.
    fruit::BBox2 all;
    for (const Part& p : doc->parts()) all.extend(p.footprintBox());
    CHECK(all.center().x == Approx(0).margin(1e-6));
    CHECK(all.center().y == Approx(0).margin(1e-6));
    CHECK(doc->revision() != rev);
    // Arranging again with the same gap changes nothing.
    CHECK_FALSE(doc->editParts([&](PartsEdit& e) { rep = arrangeParts(*doc, e, 6); }));
    CHECK_THAT(rep.message, ContainsSubstring("already"));
    doc->undo();
    for (const Part& p : doc->parts()) CHECK(p.placement().offset.x == 0);
    CHECK(doc->revision() == rev);
}

TEST_CASE("Arrange: parts lying askew are turned about the vertical to fit, and stand as they did", "[gui][parts-tools]") {
    // Five long bars lying 40 degrees round, two of them also tilted: square
    // on, each takes 130 x 12 mm; askew, a rectangle almost 110 mm deep.
    std::vector<NewPart> parts;
    for (int i = 0; i < 5; ++i) {
        NewPart n = partOf(box(130, 12, 8), "bar" + std::to_string(i), {0, 0});
        n.placement.rotation_deg = {i < 2 ? 20.0 : 0.0, 0, 40};
        parts.push_back(std::move(n));
    }
    const auto doc = jobOf(std::move(parts));
    // Not turned, they don't all fit.
    {
        const auto plain = std::make_shared<Document>(*doc);
        ToolReport rep;
        plain->editParts([&](PartsEdit& e) { rep = arrangeParts(*plain, e, 5, false); });
        CHECK(rep.done < 5);
        for (const Part& p : plain->parts()) CHECK(p.placement().rotation_deg.z == 40);
    }
    ToolReport rep;
    REQUIRE(doc->editParts([&](PartsEdit& e) { rep = arrangeParts(*doc, e, 5, true); }));
    CHECK(rep.done == 5);
    CHECK_THAT(rep.message, ContainsSubstring("All 5 parts fit"));
    CHECK_THAT(rep.message, ContainsSubstring("5 were turned to fit"));
    checkLaidOut(*doc, 5);
    for (std::size_t i = 0; i < doc->partCount(); ++i) {
        const Part& p = doc->parts()[i];
        // Only the turn about the vertical changed: it stands as it did.
        CHECK(p.placement().rotation_deg.x == (i < 2 ? 20.0 : 0.0));
        CHECK(p.placement().rotation_deg.y == 0);
        CHECK(p.placement().rotation_deg.z != 40);
        CHECK(p.fit().top == Approx(doc->parts()[i].fit().top));
        // Square on the plate: its rectangle is no bigger than the bar seen from above.
        const fruit::BBox2 b = p.footprintBox();
        CHECK(std::max(b.size().x, b.size().y) == Approx(130).margin(0.5));
        CHECK(std::min(b.size().x, b.size().y) < 20);
    }
    // Arranging again changes nothing.
    CHECK_FALSE(doc->editParts([&](PartsEdit& e) { rep = arrangeParts(*doc, e, 5, true); }));
    CHECK_THAT(rep.message, ContainsSubstring("already"));
}

TEST_CASE("Arrange: a part with no room stays where it is, and the report says so", "[gui][parts-tools]") {
    const auto doc = jobOf({partOf(box(40, 40, 10), "small", {-50, 0}), partOf(box(300, 50, 10), "huge", {5, 5})});
    ToolReport rep;
    doc->editParts([&](PartsEdit& e) { rep = arrangeParts(*doc, e, 5); });
    CHECK(rep.done == 1);
    CHECK(rep.wanted == 2);
    CHECK_THAT(rep.message, ContainsSubstring("1 of 2 parts fit"));
    CHECK_THAT(rep.message, ContainsSubstring("huge"));
    CHECK(doc->parts()[1].placement().offset.x == 5);  // untouched
}

TEST_CASE("Split: each shell its own part, standing where it was", "[gui][parts-tools]") {
    const auto doc = jobOf({partOf(twoShells(), "pair", {20, 10}), partOf(box(10, 10, 10), "other", {-60, 0})});
    doc->select(doc->parts()[0].id());
    const int id = doc->selectedId();
    CHECK(shellsOf(doc->part()) == 2);
    const fruit::BBox3 box_before = doc->part().box();
    const int rev = doc->revision();
    ToolReport rep;
    REQUIRE(doc->editParts([&](PartsEdit& e) { rep = splitPart(*doc, e, id); }));
    CHECK(rep.done == 2);
    REQUIRE(doc->partCount() == 3);
    CHECK(doc->findPart(id) == nullptr);
    CHECK(doc->revision() != rev);
    // Names, and the other part untouched.
    std::vector<std::string> names;
    for (const Part& p : doc->parts()) names.push_back(p.name());
    CHECK(std::count(names.begin(), names.end(), "pair 1") == 1);
    CHECK(std::count(names.begin(), names.end(), "pair 2") == 1);
    CHECK(doc->parts()[0].name() == "other");
    // Together they cover what the part covered, at the same height.
    fruit::BBox3 together;
    for (const Part& p : doc->parts())
        if (p.name() != "other") together.extend(p.box());
    CHECK(together.min.x == Approx(box_before.min.x));
    CHECK(together.max.x == Approx(box_before.max.x));
    CHECK(together.min.y >= box_before.min.y - 1e-6);
    CHECK(together.min.z == Approx(box_before.min.z));
    for (const Part& p : doc->parts()) CHECK(shellsOf(p) == 1);
    CHECK(doc->selectedId() == doc->parts()[1].id());
    doc->undo();
    REQUIRE(doc->partCount() == 2);
    CHECK(doc->findPart(id) != nullptr);
    CHECK(doc->revision() == rev);
}

TEST_CASE("Split: one shell is left alone and says why", "[gui][parts-tools]") {
    const auto doc = jobOf({partOf(box(10, 10, 10), "one")});
    ToolReport rep;
    const bool changed = doc->editParts([&](PartsEdit& e) { rep = splitPart(*doc, e, doc->selectedId()); });
    CHECK_FALSE(changed);
    CHECK_FALSE(rep.changed);
    CHECK_THAT(rep.message, ContainsSubstring("one shell"));
    CHECK_FALSE(doc->canUndo());
}

TEST_CASE("Merge: Join as one part keeps the shells and the places", "[gui][parts-tools]") {
    const auto doc = jobOf({partOf(box(10, 10, 10), "a", {-30, 0}), partOf(box(15, 12, 8), "b", {0, 20}),
                            partOf(box(8, 8, 20), "c", {40, -10})});
    const fruit::BBox3 before = doc->placedBox();
    const std::size_t faces = doc->placed().faceCount();
    std::vector<int> ids;
    for (const Part& p : doc->parts()) ids.push_back(p.id());
    const int rev = doc->revision();
    ToolReport rep;
    REQUIRE(doc->editParts([&](PartsEdit& e) { rep = mergeParts(*doc, e, ids, false); }));
    CHECK(rep.done == 3);
    REQUIRE(doc->partCount() == 1);
    CHECK(doc->part().name() == "a");
    CHECK(doc->part().mesh().faceCount() == faces);
    CHECK(shellsOf(doc->part()) == 3);
    CHECK(doc->part().box().min.x == Approx(before.min.x));
    CHECK(doc->part().box().max.x == Approx(before.max.x));
    CHECK(doc->part().box().max.y == Approx(before.max.y));
    CHECK(doc->part().box().min.z == Approx(before.min.z));
    CHECK(doc->part().box().max.z == Approx(before.max.z));
    CHECK(doc->revision() != rev);
    doc->undo();
    CHECK(doc->partCount() == 3);
}

TEST_CASE("Merge: only the chosen parts are joined", "[gui][parts-tools]") {
    const auto doc = jobOf({partOf(box(10, 10, 10), "a", {-30, 0}), partOf(box(10, 10, 10), "b", {0, 0}),
                            partOf(box(10, 10, 10), "c", {30, 0})});
    const std::vector<int> two = {doc->parts()[0].id(), doc->parts()[2].id()};
    ToolReport rep;
    doc->editParts([&](PartsEdit& e) { rep = mergeParts(*doc, e, two, false); });
    CHECK(doc->partCount() == 2);
    CHECK(doc->parts()[0].name() == "b");
    CHECK(doc->parts()[0].placement().offset.x == 0);  // untouched
    // One part is not enough.
    const std::vector<int> one = {doc->parts()[0].id()};
    CHECK_FALSE(doc->editParts([&](PartsEdit& e) { rep = mergeParts(*doc, e, one, false); }));
    CHECK_THAT(rep.message, ContainsSubstring("at least two"));
}

TEST_CASE("Merge: Fuse where they overlap makes one solid", "[gui][parts-tools]") {
    // Two 10 mm cubes, 5 mm into each other: 1500 mm3 as one.
    const auto doc = jobOf({partOf(box(10, 10, 10), "a", {0, 0}), partOf(box(10, 10, 10), "b", {5, 0})});
    std::vector<int> ids = {doc->parts()[0].id(), doc->parts()[1].id()};
    ToolReport rep;
    REQUIRE(doc->editParts([&](PartsEdit& e) { rep = mergeParts(*doc, e, ids, true); }));
    REQUIRE(doc->partCount() == 1);
    CHECK_THAT(rep.message, ContainsSubstring("Fused 2 parts"));
    CHECK(shellsOf(doc->part()) == 1);
    CHECK(doc->part().mesh().volume() == Approx(1500).epsilon(1e-6));
    CHECK(doc->part().box().min.x == Approx(-5));
    CHECK(doc->part().box().max.x == Approx(10));
    CHECK(doc->part().box().min.z == Approx(doc->placement().lift()));
}

TEST_CASE("Merge: Fuse says it fused when a part with a loose bit of its own overlaps another", "[gui][parts-tools]") {
    // a has two shells (its outline from x -22.5 to 22.5, the first box -22.5 to -12.5); b overlaps that first box
    // by 7.5 mm. Fused: that box and b are one shell, a's other box another, so two shells for two parts.
    const auto doc = jobOf({partOf(twoShells(), "a", {0, 0}), partOf(box(10, 10, 10), "b", {-15, -1})});
    REQUIRE(shellsOf(doc->parts()[0]) == 2);
    std::vector<int> ids = {doc->parts()[0].id(), doc->parts()[1].id()};
    ToolReport rep;
    REQUIRE(doc->editParts([&](PartsEdit& e) { rep = mergeParts(*doc, e, ids, true); }));
    REQUIRE(doc->partCount() == 1);
    CHECK(shellsOf(doc->part()) == 2);
    CHECK(doc->part().mesh().volume() == Approx(1000 + 15 * 12 * 8 + 1000 - 750).epsilon(1e-6));
    CHECK_THAT(rep.message, ContainsSubstring("Fused 2 parts"));
    CHECK_THAT(rep.message, !ContainsSubstring("nothing was fused"));

    // The same part far from b: nothing meets, and it says so with all three shells.
    const auto apart = jobOf({partOf(twoShells(), "a", {0, 0}), partOf(box(10, 10, 10), "b", {0, 60})});
    ids = {apart->parts()[0].id(), apart->parts()[1].id()};
    REQUIRE(apart->editParts([&](PartsEdit& e) { rep = mergeParts(*apart, e, ids, true); }));
    CHECK_THAT(rep.message, ContainsSubstring("nothing was fused"));
    CHECK_THAT(rep.message, ContainsSubstring("3 shells"));
}

TEST_CASE("Merge: fusing parts that do not overlap says nothing was fused; an open mesh stops it", "[gui][parts-tools]") {
    const auto apart = jobOf({partOf(box(10, 10, 10), "a", {-30, 0}), partOf(box(10, 10, 10), "b", {30, 0})});
    std::vector<int> ids = {apart->parts()[0].id(), apart->parts()[1].id()};
    ToolReport rep;
    REQUIRE(apart->editParts([&](PartsEdit& e) { rep = mergeParts(*apart, e, ids, true); }));
    CHECK_THAT(rep.message, ContainsSubstring("nothing was fused"));
    CHECK(shellsOf(apart->part()) == 2);

    fruit::TriangleMesh open = box(10, 10, 10);
    open.faces.pop_back();  // a hole
    fruit::LoadedModel lm = fruit::prepareModel(open, false);
    fruit::Placement p;
    p.offset = {30, 0};
    const auto bad = jobOf({partOf(box(10, 10, 10), "a", {-30, 0})});
    bad->addPart(NewPart{"holey", "", makePartModel(lm), p});
    ids = {bad->parts()[0].id(), bad->parts()[1].id()};
    const int rev = bad->revision();
    CHECK_FALSE(bad->editParts([&](PartsEdit& e) { rep = mergeParts(*bad, e, ids, true); }));
    CHECK_THAT(rep.message, ContainsSubstring("Can't fuse"));
    CHECK(bad->partCount() == 2);
    CHECK(bad->revision() == rev);
    // Join still works with it.
    CHECK(bad->editParts([&](PartsEdit& e) { rep = mergeParts(*bad, e, ids, false); }));
    CHECK(bad->partCount() == 1);
}

TEST_CASE("Names for copies", "[gui][parts-tools]") {
    CHECK(numberedName("bracket", {"bracket"}) == "bracket 2");
    CHECK(numberedName("bracket 2", {"bracket", "bracket 2"}) == "bracket 3");
    CHECK(numberedName("bracket", {"bracket", "bracket 2", "bracket 3"}) == "bracket 4");
    CHECK(numberedName("part A", {"part A"}) == "part A 2");
}

TEST_CASE("Collisions: the bar goes by each step's work, and moves while a big part is made a solid",
          "[gui][collisions]") {
    // A box of 12 triangles, then a ball of many thousands far from it: making the ball a solid is nearly all the
    // work. With each part an equal stretch, the bar stood at 15 % while the ball was made, then went through the
    // pairs (here none to look at) to the end.
    const auto doc = jobOf({partOf(box(10, 10, 10), "small", {-40, 0}),
                            partOf(fruit::makeSphere({0, 0, 10}, 10, 160), "big", {40, 0})});
    REQUIRE(doc->parts()[1].placed().faceCount() > 10000);
    std::vector<std::pair<std::string, double>> seen;
    const CollisionReport r = checkCollisions(*doc, 2.0, fruit::JobControl([&](std::string_view stage, double f) {
                                                  seen.emplace_back(std::string(stage), f);
                                              }));
    CHECK(r.clear());
    REQUIRE_FALSE(seen.empty());
    std::set<double> solid;
    for (std::size_t i = 0; i < seen.size(); ++i) {
        if (i > 0) CHECK(seen[i].second >= seen[i - 1].second);
        if (seen[i].first == "solid") solid.insert(seen[i].second);
    }
    REQUIRE(solid.size() >= 4);  // two steps inside the making of each
    CHECK(*solid.begin() < 0.01);  // the box: next to nothing
    CHECK(*solid.rbegin() > 0.4);  // the ball: the bar moves while it is made
}

TEST_CASE("Collisions: overlapping, close and clear pairs", "[gui][collisions]") {
    // a: x -10..10; b overlaps it; c is 1 mm from b; d is far.
    const auto doc = jobOf({partOf(box(20, 20, 10), "a", {0, 0}), partOf(box(20, 20, 10), "b", {15, 0}),
                            partOf(box(20, 20, 10), "c", {36, 0}), partOf(box(20, 20, 10), "d", {-80, 0})});
    const CollisionReport r = checkCollisions(*doc, 2.0, fruit::JobControl::none());
    CHECK(r.revision == doc->revision());
    CHECK(r.parts == 4);
    CHECK(r.not_checked.empty());
    REQUIRE(r.problems.size() == 2);
    const int a = doc->parts()[0].id(), b = doc->parts()[1].id(), c = doc->parts()[2].id();
    CHECK(r.problems[0].a == a);
    CHECK(r.problems[0].b == b);
    CHECK(r.problems[0].overlaps);
    CHECK(r.problems[0].overlap_mm3 == Approx(5 * 20 * 10).epsilon(1e-3));
    CHECK(r.problems[1].a == b);
    CHECK(r.problems[1].b == c);
    CHECK_FALSE(r.problems[1].overlaps);
    CHECK(r.problems[1].gap == Approx(1.0).margin(1e-3));
    CHECK(r.overlapping() == 1);
    CHECK_FALSE(r.clear());
    CHECK_THAT(describePair(r.problems[0]), ContainsSubstring("overlap"));
    CHECK_THAT(describePair(r.problems[1]), ContainsSubstring("1.0 mm apart"));
    // A smaller least gap lets the close pair go.
    const CollisionReport r2 = checkCollisions(*doc, 0.5, fruit::JobControl::none());
    CHECK(r2.problems.size() == 1);
}

TEST_CASE("Collisions: parts that touch, a mirrored part, one part, an open mesh", "[gui][collisions]") {
    const auto touch = jobOf({partOf(box(20, 20, 10), "a", {0, 0}), partOf(box(20, 20, 10), "b", {20, 0})});
    const CollisionReport t = checkCollisions(*touch, 2.0, fruit::JobControl::none());
    REQUIRE(t.problems.size() == 1);
    CHECK_FALSE(t.problems[0].overlaps);
    CHECK(t.problems[0].gap == Approx(0).margin(1e-6));
    CHECK_THAT(describePair(t.problems[0]), ContainsSubstring("touch"));

    // Mirroring moves nothing but turns the mesh inside out in its own frame: still found.
    touch->select(touch->parts()[1].id());
    touch->mirror(0);
    CHECK(checkCollisions(*touch, 2.0, fruit::JobControl::none()).problems.size() == 1);
    touch->undo();

    const auto one = jobOf({partOf(box(20, 20, 10), "a")});
    const CollisionReport o = checkCollisions(*one, 2.0, fruit::JobControl::none());
    CHECK(o.problems.empty());
    CHECK(o.pairs_checked == 0);

    fruit::TriangleMesh open = box(10, 10, 10);
    open.faces.pop_back();
    const auto bad = jobOf({partOf(box(20, 20, 10), "a", {-30, 0})});
    fruit::Placement p;
    p.offset = {30, 0};
    bad->addPart(NewPart{"holey", "", makePartModel(fruit::prepareModel(open, false)), p});
    const CollisionReport b = checkCollisions(*bad, 2.0, fruit::JobControl::none());
    REQUIRE(b.not_checked.size() == 1);
    CHECK(b.not_checked[0].part == bad->parts()[1].id());
    CHECK_FALSE(b.not_checked[0].why.empty());
    CHECK_FALSE(b.clear());
}

TEST_CASE("Collisions: can be cancelled", "[gui][collisions]") {
    const auto doc = jobOf({partOf(box(20, 20, 10), "a", {0, 0}), partOf(box(20, 20, 10), "b", {15, 0})});
    fruit::JobControl ctl;
    ctl.cancel();
    CHECK_THROWS_AS(checkCollisions(*doc, 2.0, ctl), fruit::Cancelled);
}

TEST_CASE("Merge: Fuse in two halves (the app's background job) gives what fusing at once does", "[gui][parts-tools]") {
    const auto doc = jobOf({partOf(box(10, 10, 10), "a", {0, 0}), partOf(box(10, 10, 10), "b", {5, 0})});
    const std::vector<int> ids = {doc->parts()[0].id(), doc->parts()[1].id()};
    std::vector<std::pair<std::string, fruit::TriangleMesh>> meshes;
    for (const Part& p : doc->parts()) meshes.emplace_back(p.name(), p.placed());

    // Cancelled before it starts: nothing comes back.
    const fruit::JobControl stopped;
    stopped.cancel();
    CHECK_THROWS_AS(fuseMeshes(meshes, stopped), fruit::Cancelled);

    FuseResult f = fuseMeshes(meshes, fruit::JobControl::none());
    REQUIRE(f.ok);
    ToolReport rep;
    REQUIRE(doc->editParts([&](PartsEdit& e) { rep = mergeFused(*doc, e, ids, std::move(f.mesh)); }));
    REQUIRE(doc->partCount() == 1);
    CHECK_THAT(rep.message, ContainsSubstring("Fused 2 parts"));
    CHECK(doc->part().mesh().volume() == Approx(1500).epsilon(1e-6));
    CHECK(doc->part().box().min.z == Approx(doc->placement().lift()));

    // A part removed while it worked: nothing is applied, and it says so.
    const auto two = jobOf({partOf(box(10, 10, 10), "a", {0, 0}), partOf(box(10, 10, 10), "b", {5, 0})});
    std::vector<int> gone = {two->parts()[0].id(), two->parts()[1].id() + 100};
    CHECK_FALSE(two->editParts([&](PartsEdit& e) { rep = mergeFused(*two, e, gone, fruit::TriangleMesh{}); }));
    CHECK_THAT(rep.message, ContainsSubstring("changed while they were being fused"));
    CHECK(two->partCount() == 2);

    // An open mesh stops it with the reason, as before.
    fruit::TriangleMesh open = box(10, 10, 10);
    open.faces.pop_back();
    const FuseResult bad = fuseMeshes({{"a", open}, {"b", meshes[1].second}}, fruit::JobControl::none());
    CHECK_FALSE(bad.ok);
    CHECK_THAT(bad.message, ContainsSubstring("Can't fuse: a"));
}


// ---- Arrange's layouts and the supports that move with the parts ----

namespace {

// The least distance between two convex outlines (0 when they overlap).
double outlineGap(const std::vector<fruit::Vec2>& a, const std::vector<fruit::Vec2>& b) {
    auto inside = [](const fruit::Vec2& p, const std::vector<fruit::Vec2>& poly) {
        for (std::size_t i = 0; i < poly.size(); ++i) {
            const fruit::Vec2 &u = poly[i], &v = poly[(i + 1) % poly.size()];
            if ((v.x - u.x) * (p.y - u.y) - (v.y - u.y) * (p.x - u.x) < 0) return false;
        }
        return true;
    };
    auto seg = [](const fruit::Vec2& p, const fruit::Vec2& u, const fruit::Vec2& v) {
        const fruit::Vec2 d = v - u;
        const double t = std::clamp(((p.x - u.x) * d.x + (p.y - u.y) * d.y) / std::max(1e-12, d.x * d.x + d.y * d.y), 0.0, 1.0);
        return std::hypot(p.x - (u.x + d.x * t), p.y - (u.y + d.y * t));
    };
    for (const auto& p : a)
        if (inside(p, b)) return 0;
    for (const auto& p : b)
        if (inside(p, a)) return 0;
    double best = 1e300;
    for (const auto& p : a)
        for (std::size_t i = 0; i < b.size(); ++i) best = std::min(best, seg(p, b[i], b[(i + 1) % b.size()]));
    for (const auto& p : b)
        for (std::size_t i = 0; i < a.size(); ++i) best = std::min(best, seg(p, a[i], a[(i + 1) % a.size()]));
    return best;
}

// Convex parts' outlines at least `gap` apart, and on the plate.
void checkApart(const Document& d, double gap) {
    const auto& ps = d.parts();
    for (std::size_t i = 0; i < ps.size(); ++i) {
        CHECK(ps[i].fit().fits);
        for (std::size_t j = i + 1; j < ps.size(); ++j) CHECK(outlineGap(ps[i].footprint(), ps[j].footprint()) >= gap - 0.05);
    }
}

// Supports made for `doc` as it is, kept as the job keeps them.
void makeSupports(Document& doc) {
    const SupportResult r = generate(doc, doc.supports.choices, doc.visibleInPrinter(), fruit::JobControl::none());
    doc.supports.result = std::make_shared<const SupportResult>(r);
    doc.supports.result_revision = doc.revision();
    doc.supports.result_settings = doc.supportSettings();
}

// A slab with a shelf under it: something for tips to hold.
fruit::TriangleMesh shelf() {
    fruit::TriangleMesh m = fruit::makeBox({0, 0, 0}, {24, 14, 3});
    m.append(fruit::makeBox({0, 0, 3}, {4, 14, 12}));
    return m;
}

}  // namespace

TEST_CASE("Arrange's layouts: up to four, each fitting every part and standing it as it stood", "[gui][parts-tools]") {
    std::vector<NewPart> parts;
    for (int i = 0; i < 4; ++i) {
        NewPart n = partOf(box(110, 12, 8), "bar" + std::to_string(i), {0, 0});
        n.placement.rotation_deg = {i < 2 ? 15.0 : 0.0, 0, 35};
        parts.push_back(std::move(n));
    }
    const auto doc = jobOf(std::move(parts));
    const LayoutSearch s = findLayouts(*doc, 2, true, fruit::JobControl::none());
    REQUIRE(s.choices.size() >= 2);
    CHECK(s.choices.size() <= 4);
    CHECK(s.candidates >= s.choices.size());
    CHECK(s.choices[0].title == "Recommended");
    CHECK_FALSE(s.supports);
    for (std::size_t c = 0; c < s.choices.size(); ++c) {
        CHECK(s.choices[c].layout.placed == 4);
        CHECK(s.choices[c].picture.w == 568);
        CHECK(s.choices[c].picture.rgba.size() == 568u * 320u * 4u);
        const auto copy = std::make_shared<Document>(*doc);
        ToolReport rep;
        REQUIRE(copy->editParts([&](PartsEdit& e) { rep = applyLayout(*copy, e, s, static_cast<int>(c)); }));
        CHECK(rep.done == 4);
        CHECK_THAT(rep.message, ContainsSubstring("all 4 parts fit"));
        // Room for each raft (no supports yet: half a foot, the pad's brim and a Full slab's margin
        // past the outline) and the gap between them.
        const fruit::TreeConfig tc = treeConfig(doc->supports.choices);
        const double reach =
            tc.base_diameter / 2 + tc.pad_brim + (tc.raft == fruit::RaftStyle::Full ? tc.full_raft_margin : 0.0);
        checkApart(*copy, 2 + 2 * reach);
        for (std::size_t i = 0; i < 4; ++i) {
            const Part& p = copy->parts()[i];
            CHECK(p.placement().rotation_deg.x == (i < 2 ? 15.0 : 0.0));  // only the turn about the vertical changed
            CHECK(p.placement().rotation_deg.y == 0);
            CHECK(p.fit().top == Approx(doc->parts()[i].fit().top));
        }
    }
}

TEST_CASE("Arrange moves the supports with the parts, and says when they need making again", "[gui][parts-tools][slow]") {
    auto doc = jobOf({partOf(shelf(), "a", {-40, 0}), partOf(shelf(), "b", {40, 0})});
    makeSupports(*doc);
    REQUIRE(doc->supports.result);
    REQUIRE_FALSE(doc->supports.result->planned.empty());
    const auto before = std::make_shared<const Document>(*doc);
    // Moved and turned about the vertical: each tip goes with its part and stays on it.
    REQUIRE(doc->editParts([&](PartsEdit& e) {
        PartState* a = e.find(doc->parts()[0].id());
        a->placement.offset = {-20, 25};
        a->placement.rotation_deg.z = 90;
        e.find(doc->parts()[1].id())->placement.offset = {30, 30};
    }));
    const SupportResult& r = *before->supports.result;
    MovedTips mt = moveTips(*before, *doc, r);
    REQUIRE(mt.ok);
    REQUIRE(mt.plan.points.size() == r.planned.size());
    const fruit::AabbTree onto(doc->placed());
    for (const fruit::SupportPoint& p : mt.plan.points) CHECK(onto.closest(p.pos).distance < 1e-6);
    // Built again from them: the same tips, made for the job as it is now.
    const SupportResult again = finishWithEdits(*doc, doc->supports.choices, mt.plan, doc->supports.edits, fruit::JobControl::none());
    CHECK(again.planned.size() == r.planned.size());
    CHECK(again.tips == r.tips);

    // Tilted: not just moved, so they need making again.
    auto tilted = std::make_shared<Document>(*before);
    tilted->editParts([&](PartsEdit& e) { e.find(tilted->parts()[0].id())->placement.rotation_deg.x = 30; });
    const MovedTips no = moveTips(*before, *tilted, r);
    CHECK_FALSE(no.ok);
    CHECK_THAT(no.why, ContainsSubstring("changed more than where it stands"));
}

TEST_CASE("Supports planned for the hinge move only towards it", "[gui][parts-tools][slow]") {
    auto doc = jobOf({partOf(shelf(), "a", {0, 0})});
    SupportChoices c = doc->supports.choices;
    c.hinge = fruit::HingeSide::PlusY;  // the hinge at the back: the peel pulls hardest at the front
    doc->supports.choices = c;
    makeSupports(*doc);
    REQUIRE(doc->supports.result->cfg.peel_bias > 0);
    const auto before = std::make_shared<const Document>(*doc);
    auto moveTo = [&](fruit::Vec2 at) {
        auto d = std::make_shared<Document>(*before);
        d->editParts([&](PartsEdit& e) { e.find(d->parts()[0].id())->placement.offset = at; });
        return moveTips(*before, *d, *before->supports.result);
    };
    CHECK(moveTo({20, 30}).ok);    // towards the hinge: no more pull than planned for
    CHECK(moveTo({20, 2}).ok);     // a little way the other way: within the allowance
    const MovedTips away = moveTo({0, -40});
    CHECK_FALSE(away.ok);
    CHECK_THAT(away.why, ContainsSubstring("hinge"));
}


// ---- Duplicate: room wherever the plate is clear ----

namespace {

ToolReport duplicateOf(Document& doc, int part, int copies) {
    doc.select(doc.parts()[static_cast<std::size_t>(part)].id());
    ToolReport r;
    doc.editParts([&](PartsEdit& e) { r = duplicatePart(doc, e, copies, kPartGap); });
    return r;
}

}  // namespace

TEST_CASE("Duplicate: the room between parts counts, not only the room round them all", "[gui][parts-tools]") {
    // Two brackets at opposite corners of an otherwise empty plate. The
    // rectangle round both covers nearly all of it, and Duplicate used to look
    // for room only outside that: "No copy fitted".
    const auto doc = jobOf({partOf(box(30, 20, 24), "a", {-80, -40}), partOf(box(30, 20, 24), "b", {80, 40})});
    const ToolReport one = duplicateOf(*doc, 0, 1);
    CHECK(one.done == 1);
    CHECK_THAT(one.message, ContainsSubstring("Made 1 copy"));
    REQUIRE(doc->partCount() == 3);
    checkLaidOut(*doc, kPartGap);
    // Right beside the part copied, as near as the gap lets it.
    const fruit::Vec2 at = doc->parts()[2].placement().offset;
    CHECK(std::hypot(at.x + 80, at.y + 40) == Approx(30 + kPartGap));
    const ToolReport more = duplicateOf(*doc, 0, 6);
    CHECK(more.done == 6);
    checkLaidOut(*doc, kPartGap);

    // Three spread across the plate, the middle one copied: also refused before.
    const auto three = jobOf({partOf(box(30, 20, 24), "a", {-80, -40}), partOf(box(30, 20, 24), "b", {0, 0}),
                              partOf(box(30, 20, 24), "c", {80, 40})});
    CHECK(duplicateOf(*three, 1, 4).done == 4);
    checkLaidOut(*three, kPartGap);
}

TEST_CASE("Duplicate: a small part beside big ones gets its copies beside it", "[gui][parts-tools]") {
    // As in the job it was reported on: two big moulds side by side and a nut
    // at the plate's right edge, only just over the gap from the lid. The plate
    // in front of the nut and behind it is clear; the old search said "No copy
    // fitted", while Add a part found room there.
    const auto doc = jobOf({partOf(box(88, 96.6, 64), "mould", {-52, 0}), partOf(box(88.2, 94.3, 50), "lid", {41.3, 0}),
                            partOf(box(10.9, 10.9, 4), "nut", {96, 0})});
    const ToolReport rep = duplicateOf(*doc, 2, 4);
    CHECK(rep.done == 4);
    CHECK_THAT(rep.message, ContainsSubstring("Made 4 copies"));
    REQUIRE(doc->partCount() == 7);
    checkLaidOut(*doc, kPartGap);
    for (std::size_t i = 3; i < 7; ++i) {
        CHECK(doc->parts()[i].placement().offset.x == Approx(96));  // in line with it, in front and behind
        CHECK(doc->parts()[i].name().rfind("nut ", 0) == 0);
    }
}

TEST_CASE("Duplicate: copies of a part lying askew keep its turn and are kept apart by its outline", "[gui][parts-tools]") {
    NewPart bar = partOf(box(80, 8, 5), "bar");
    bar.placement.rotation_deg = {0, 0, 30};
    const auto doc = jobOf({bar});
    const ToolReport rep = duplicateOf(*doc, 0, 5);
    CHECK(rep.done == 5);
    for (const Part& p : doc->parts()) CHECK(p.placement().rotation_deg.z == 30);
    checkApart(*doc, kPartGap);
    // Side by side along their length: closer than their rectangles would let them be.
    CHECK(doc->parts()[0].footprintBox().overlaps(doc->parts()[1].footprintBox()));
}

TEST_CASE("Duplicate: a raft that reaches further than half the gap keeps clear of the others'", "[gui][parts-tools]") {
    const auto doc = jobOf({partOf(box(30, 20, 10), "a")});
    doc->supports.choices.raft.frame = true;  // a frame round the pads: the raft reaches well past the part
    const fruit::TreeConfig tc = treeConfig(doc->supports.choices);
    const double reach = tc.base_diameter / 2 + fruit::raftPastFoot(tc);
    REQUIRE(reach > kPartGap / 2);
    CHECK(duplicateOf(*doc, 0, 4).done == 4);
    checkApart(*doc, 2 * reach);

    // Flat on the plate, with no raft: the gap is all they need.
    NewPart flat = partOf(box(30, 20, 10), "flat");
    flat.placement.on_plate = true;
    const auto plain = jobOf({flat});
    plain->supports.choices.raft.frame = true;
    CHECK(duplicateOf(*plain, 0, 4).done == 4);
    checkApart(*plain, kPartGap);
    double least = 1e300;
    for (std::size_t i = 1; i < plain->partCount(); ++i)
        least = std::min(least, outlineGap(plain->parts()[0].footprint(), plain->parts()[i].footprint()));
    CHECK(least < 2 * reach);
}

TEST_CASE("Duplicate: says in words why no copy fits", "[gui][parts-tools]") {
    // In the middle and 90 mm wide: no room either side, but there would be if it moved.
    const auto middle = jobOf({partOf(box(90, 90, 10), "slab")});
    ToolReport r = duplicateOf(*middle, 0, 1);
    CHECK(r.done == 0);
    CHECK_THAT(r.message, ContainsSubstring("No copy fitted beside slab where it stands"));
    CHECK_THAT(r.message, ContainsSubstring("move it to one side first"));
    // 120 mm wide: the plate can't hold two.
    const auto wide = jobOf({partOf(box(120, 90, 10), "tray")});
    r = duplicateOf(*wide, 0, 1);
    CHECK(r.done == 0);
    CHECK_THAT(r.message, ContainsSubstring("the plate is too small for two of tray (120.0 × 90.0 mm each, 5 mm apart)"));
    // Bigger than the plate.
    const auto huge = jobOf({partOf(box(250, 50, 10), "beam")});
    r = duplicateOf(*huge, 0, 1);
    CHECK(r.done == 0);
    CHECK_THAT(r.message, ContainsSubstring("beam is bigger than the plate"));
    // The others take the room, and it moving would not make enough.
    const auto three = jobOf({partOf(box(60, 100, 10), "a", {-70, 0}), partOf(box(60, 100, 10), "b", {0, 0}),
                              partOf(box(60, 100, 10), "c", {70, 0})});
    r = duplicateOf(*three, 1, 1);
    CHECK(r.done == 0);
    CHECK_THAT(r.message, ContainsSubstring("no clear spot on the plate is big enough for one (60.0 × 100.0 mm, 5 mm from the other parts)"));
    CHECK_THAT(r.message, ContainsSubstring("Arrange may make room"));
    CHECK(three->partCount() == 3);
    CHECK_FALSE(three->canUndo());
}

TEST_CASE("Duplicate: with supports made, the copies' rafts keep clear of the feet beside them", "[gui][parts-tools][slow]") {
    auto doc = jobOf({partOf(shelf(), "a", {0, 0})});
    makeSupports(*doc);
    bool fresh = false;
    const std::vector<fruit::ops::NestPart> above = partsFromAbove(*doc, fresh);
    REQUIRE(fresh);
    const std::vector<fruit::ops::NestDisk> feet = above[0].disks;
    REQUIRE_FALSE(feet.empty());
    const fruit::Vec2 from = doc->part().placement().offset;
    CHECK(duplicateOf(*doc, 0, 3).done == 3);
    checkApart(*doc, kPartGap);
    // Each part's feet and pads where they are (a copy's where the part's would be, moved with it).
    for (std::size_t i = 0; i < doc->partCount(); ++i)
        for (std::size_t j = i + 1; j < doc->partCount(); ++j) {
            const fruit::Vec2 di = doc->parts()[i].placement().offset - from, dj = doc->parts()[j].placement().offset - from;
            for (const fruit::ops::NestDisk& a : feet)
                for (const fruit::ops::NestDisk& b : feet)
                    CHECK(fruit::distance(a.at + di, b.at + dj) >= a.radius + b.radius - 1e-6);
        }
}
