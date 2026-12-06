// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
// The plate's marks in the 3D view: "Front" beyond the front edge, and the
// vat's hinge, when the Printer page has it, along the edge it names; none of
// it on the plate, and the words reading from the front from above and below.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

#include "Calibration.h"
#include "PlateMarks.h"

using Catch::Approx;
using namespace gui;

namespace {

const fruit::PrinterProfile kPrinter = fruit::PrinterProfile::saturn4Ultra16k();
const float kHx = static_cast<float>(kPrinter.build_x / 2), kHy = static_cast<float>(kPrinter.build_y / 2);

struct Bounds {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    float w() const { return x1 - x0; }
    float h() const { return y1 - y0; }
    float cx() const { return (x0 + x1) / 2; }
    float cy() const { return (y0 + y1) / 2; }
};

Bounds bounds(const Renderer::PlateMark& m) {
    Bounds b;
    for (std::size_t i = 0; i + 2 < m.triangles.size(); i += 3) {
        b.x0 = std::min(b.x0, m.triangles[i]), b.x1 = std::max(b.x1, m.triangles[i]);
        b.y0 = std::min(b.y0, m.triangles[i + 1]), b.y1 = std::max(b.y1, m.triangles[i + 1]);
    }
    return b;
}

// The marks in one colour drawn for a camera above the plate (`above`) or below it, or for both (the bar).
std::vector<const Renderer::PlateMark*> find(const std::vector<Renderer::PlateMark>& marks, unsigned rgb, bool above,
                                             bool below) {
    std::vector<const Renderer::PlateMark*> out;
    for (const auto& m : marks)
        if (m.rgb == rgb && m.above == above && m.below == below) out.push_back(&m);
    return out;
}

// The word's corners within a sliver of its top (or bottom) edge all lie in its first quarter or so: the top of the
// F of "Front", the only capital, where it reads from the front. (Turned over, that edge would be the letters' feet
// along the whole word; turned round, the F's top at the far end.)
bool fTopAlong(const Renderer::PlateMark& m, bool top) {
    const Bounds b = bounds(m);
    const float sliver = 0.03f * b.h();
    int n = 0;
    for (std::size_t i = 0; i + 2 < m.triangles.size(); i += 3) {
        const float y = m.triangles[i + 1];
        if (top ? y < b.y1 - sliver : y > b.y0 + sliver) continue;
        ++n;
        if (m.triangles[i] > b.x0 + 0.3f * b.w()) return false;
    }
    return n > 0;
}

}  // namespace

TEST_CASE("Plate marks: \"Front\" lies just beyond the plate's front edge, under its middle", "[gui]") {
    const auto marks = plateMarks(kPrinter, std::nullopt);
    REQUIRE(marks.size() == 2);  // the word for a camera above the plate, and for one below it
    const auto above = find(marks, kFrontMarkRgb, true, false), below = find(marks, kFrontMarkRgb, false, true);
    REQUIRE(above.size() == 1);
    REQUIRE(below.size() == 1);
    for (const auto* m : {above[0], below[0]}) {
        REQUIRE(!m->triangles.empty());
        REQUIRE(m->triangles.size() % 9 == 0);  // whole triangles
        const Bounds b = bounds(*m);
        CHECK(b.y1 == Approx(-kHy - kPlateMarkGap).margin(0.01));  // the gap from the edge
        CHECK(b.cx() == Approx(0).margin(0.01));                    // under the plate's middle
        CHECK(b.h() == Approx(kPlateMarkLetters).margin(0.25));     // capital height (round letters overshoot a little)
        // Flat, just over the plate's plane.
        for (std::size_t i = 2; i < m->triangles.size(); i += 3) CHECK(m->triangles[i] == Approx(0.03f));
    }
}

TEST_CASE("Plate marks: the words read from the front, from above and from below", "[gui]") {
    const auto marks = plateMarks(kPrinter, std::nullopt);
    const auto above = find(marks, kFrontMarkRgb, true, false), below = find(marks, kFrontMarkRgb, false, true);
    REQUIRE(above.size() == 1);
    REQUIRE(below.size() == 1);
    // From above, the tops of the letters point to the back (+Y), the word running left to right (+X); its front
    // edge is the letters' feet, along the whole word.
    CHECK(fTopAlong(*above[0], true));
    CHECK_FALSE(fTopAlong(*above[0], false));
    // From below, the plate's front is at the top of the picture: the word is the same one turned over front to back,
    // corner for corner, so it still reads left to right with its tops toward the front.
    const auto& a = above[0]->triangles;
    const auto& b = below[0]->triangles;
    REQUIRE(a.size() == b.size());
    const float mid = bounds(*above[0]).cy();
    bool mirrored = true;
    for (std::size_t i = 0; i + 2 < a.size(); i += 3)
        mirrored = mirrored && std::abs(b[i] - a[i]) < 1e-4f && std::abs(b[i + 1] - (2 * mid - a[i + 1])) < 1e-3f;
    CHECK(mirrored);
    CHECK(fTopAlong(*below[0], false));
    CHECK_FALSE(fTopAlong(*below[0], true));
}

TEST_CASE("Plate marks: the hinge is a bar along the edge the Printer page names, with \"Hinge\" beyond it", "[gui]") {
    const float bar_in = static_cast<float>(kHingeBarGap), bar_out = static_cast<float>(kHingeBarGap + kHingeBarWidth);
    const float bar_end = static_cast<float>(kHingeBarInset - kHingeBarWidth / 2);  // its round ends, from the corners
    for (HingeChoice c : {HingeChoice::Back, HingeChoice::Left, HingeChoice::Right, HingeChoice::Front}) {
        INFO(hingeLabel(c));
        const auto marks = plateMarks(kPrinter, plateSide(c));
        const auto bars = find(marks, kHingeMarkRgb, true, true);
        const auto words = find(marks, kHingeMarkRgb, true, false);
        REQUIRE(bars.size() == 1);
        REQUIRE(words.size() == 1);
        REQUIRE(find(marks, kHingeMarkRgb, false, true).size() == 1);  // the word for a camera below
        const Bounds bar = bounds(*bars[0]), word = bounds(*words[0]);
        const auto fronts = find(marks, kFrontMarkRgb, true, false);
        REQUIRE(fronts.size() == 1);
        const Bounds front = bounds(*fronts[0]);
        switch (c) {
            case HingeChoice::Back:  // the far edge from "Front"
                CHECK(bar.y0 == Approx(kHy + bar_in).margin(0.01));
                CHECK(bar.y1 == Approx(kHy + bar_out).margin(0.01));
                CHECK(bar.x0 == Approx(-kHx + bar_end).margin(0.01));
                CHECK(bar.x1 == Approx(kHx - bar_end).margin(0.01));
                CHECK(word.y0 == Approx(kHy + bar_out + kPlateMarkGap).margin(0.01));
                CHECK(word.cx() == Approx(0).margin(0.01));
                break;
            case HingeChoice::Left:  // the printer's left is the plate's +X: the print hangs upside down
                CHECK(bar.x0 == Approx(kHx + bar_in).margin(0.01));
                CHECK(bar.x1 == Approx(kHx + bar_out).margin(0.01));
                CHECK(bar.y0 == Approx(-kHy + bar_end).margin(0.01));
                CHECK(bar.y1 == Approx(kHy - bar_end).margin(0.01));
                CHECK(word.x0 == Approx(kHx + bar_out + kPlateMarkGap).margin(0.01));
                CHECK(word.cy() == Approx(0).margin(0.01));
                break;
            case HingeChoice::Right:  // and its right the plate's −X
                CHECK(bar.x1 == Approx(-kHx - bar_in).margin(0.01));
                CHECK(bar.x0 == Approx(-kHx - bar_out).margin(0.01));
                CHECK(bar.y0 == Approx(-kHy + bar_end).margin(0.01));
                CHECK(bar.y1 == Approx(kHy - bar_end).margin(0.01));
                CHECK(word.x1 == Approx(-kHx - bar_out - kPlateMarkGap).margin(0.01));
                CHECK(word.cy() == Approx(0).margin(0.01));
                break;
            case HingeChoice::Front:  // the bar, "Hinge", then "Front" furthest out
                CHECK(bar.y1 == Approx(-kHy - bar_in).margin(0.01));
                CHECK(bar.y0 == Approx(-kHy - bar_out).margin(0.01));
                CHECK(word.y1 == Approx(-kHy - bar_out - kPlateMarkGap).margin(0.01));
                CHECK(front.y1 == Approx(word.y0 - kPlateMarkGap).margin(0.01));
                break;
        }
        // "Front" stays where it is without a hinge, unless the hinge took its place.
        if (c != HingeChoice::Front) CHECK(front.y1 == Approx(-kHy - kPlateMarkGap).margin(0.01));
    }
}

TEST_CASE("Plate marks: nothing lies on the plate, so no part ever stands on a mark", "[gui]") {
    std::vector<std::optional<fruit::HingeSide>> hinges = {std::nullopt};
    for (HingeChoice c : {HingeChoice::Back, HingeChoice::Left, HingeChoice::Right, HingeChoice::Front})
        hinges.push_back(plateSide(c));
    for (const auto& h : hinges)
        for (const auto& m : plateMarks(kPrinter, h))
            for (std::size_t i = 0; i + 2 < m.triangles.size(); i += 3)
                CHECK((std::abs(m.triangles[i]) > kHx || std::abs(m.triangles[i + 1]) > kHy));
}
