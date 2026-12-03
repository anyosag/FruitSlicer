// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "PlateMarks.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace gui {

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kZ = 0.03f;  // just over the plate's own plane (its grid lies at 0.02)

// A word's letters lying flat, reading from the front for a camera above
// (the tops of the letters toward +Y), and their bounds: the faces the Label
// tool's letters show.
struct Word {
    std::vector<float> xy;  // x, y per corner, three corners a triangle
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float w() const { return x1 - x0; }
    float h() const { return y1 - y0; }
};

Word word(const char* s, const fruit::ops::FontData& font) {
    fruit::ops::TextStyle st;
    st.height = kPlateMarkLetters;
    st.depth = 1.0;
    st.curve_tolerance = 0.03;
    st.font = font;
    const fruit::ops::TextResult t = fruit::ops::makeTextSolid(s, st);
    Word w;
    if (!t.ok) return w;
    bool first = true;
    for (const auto& f : t.mesh.faces) {
        const fruit::Vec3* v[3] = {&t.mesh.vertices[f[0]], &t.mesh.vertices[f[1]], &t.mesh.vertices[f[2]]};
        // The letters' faces, on top: not their sides or their backs.
        if (v[0]->z < st.depth / 2 || v[1]->z < st.depth / 2 || v[2]->z < st.depth / 2) continue;
        for (const fruit::Vec3* p : v) {
            const float x = static_cast<float>(p->x), y = static_cast<float>(p->y);
            w.xy.push_back(x);
            w.xy.push_back(y);
            if (first) w.x0 = w.x1 = x, w.y0 = w.y1 = y, first = false;
            w.x0 = std::min(w.x0, x), w.x1 = std::max(w.x1, x);
            w.y0 = std::min(w.y0, y), w.y1 = std::max(w.y1, y);
        }
    }
    return w;
}

// The word with its middle at (cx, cy): as it is for a camera above the
// plate, or turned over front to back for one below it, so that from below
// it still reads from the front.
std::vector<float> placed(const Word& w, float cx, float cy, bool below) {
    std::vector<float> out;
    out.reserve(w.xy.size() / 2 * 3);
    const float mx = (w.x0 + w.x1) / 2, my = (w.y0 + w.y1) / 2;
    for (std::size_t i = 0; i + 1 < w.xy.size(); i += 2) {
        const float y = w.xy[i + 1] - my;
        out.insert(out.end(), {cx + w.xy[i] - mx, cy + (below ? -y : y), kZ});
    }
    return out;
}

// A bar with round ends, `width` wide, its middle line from (ax, ay) to
// (bx, by): a fan of triangles from its middle.
std::vector<float> bar(float ax, float ay, float bx, float by, float width) {
    const float len = std::max(std::hypot(bx - ax, by - ay), 1e-6f);
    const float ux = (bx - ax) / len, uy = (by - ay) / len;  // along
    const float nx = -uy, ny = ux;                           // across
    const float r = width / 2;
    constexpr int kSteps = 10;  // segments round each end
    std::vector<float> rim;     // x, y round the outline
    for (int i = 0; i <= kSteps; ++i) {  // round the end at b, from one side to the other
        const float t = -kPi / 2 + kPi * static_cast<float>(i) / kSteps;
        rim.push_back(bx + r * (ux * std::cos(t) + nx * std::sin(t)));
        rim.push_back(by + r * (uy * std::cos(t) + ny * std::sin(t)));
    }
    for (int i = 0; i <= kSteps; ++i) {  // and back round the end at a
        const float t = -kPi / 2 + kPi * static_cast<float>(i) / kSteps;
        rim.push_back(ax - r * (ux * std::cos(t) + nx * std::sin(t)));
        rim.push_back(ay - r * (uy * std::cos(t) + ny * std::sin(t)));
    }
    const float mx = (ax + bx) / 2, my = (ay + by) / 2;
    const std::size_t n = rim.size() / 2;
    std::vector<float> out;
    out.reserve(n * 9);
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = (i + 1) % n;
        out.insert(out.end(), {mx, my, kZ, rim[2 * i], rim[2 * i + 1], kZ, rim[2 * j], rim[2 * j + 1], kZ});
    }
    return out;
}

}  // namespace

std::vector<Renderer::PlateMark> plateMarks(const fruit::PrinterProfile& printer,
                                            std::optional<fruit::HingeSide> hinge, const fruit::ops::FontData& font) {
    using fruit::HingeSide;
    const float hx = static_cast<float>(printer.build_x / 2), hy = static_cast<float>(printer.build_y / 2);
    std::vector<Renderer::PlateMark> marks;
    // Both forms of a word beyond the plate's `edge`, its near side `out` mm
    // from it, the way it reads from the front. Returns how far out it reaches.
    const auto words = [&](const Word& w, HingeSide edge, float out, unsigned rgb) {
        if (w.xy.empty()) return out;
        float cx = 0, cy = 0, reach = 0;
        switch (edge) {
            case HingeSide::MinusY: cy = -hy - out - w.h() / 2, reach = w.h(); break;
            case HingeSide::PlusY: cy = hy + out + w.h() / 2, reach = w.h(); break;
            case HingeSide::PlusX: cx = hx + out + w.w() / 2, reach = w.w(); break;
            case HingeSide::MinusX: cx = -hx - out - w.w() / 2, reach = w.w(); break;
        }
        marks.push_back({rgb, placed(w, cx, cy, false), true, false});
        marks.push_back({rgb, placed(w, cx, cy, true), false, true});
        return out + reach;
    };
    float front_out = static_cast<float>(kPlateMarkGap);  // where "Front" starts, beyond the front edge
    if (hinge) {
        // The bar along the hinge's edge, short of its corners, then the word beyond it.
        const float mid = static_cast<float>(kHingeBarGap + kHingeBarWidth / 2);
        const float in = static_cast<float>(kHingeBarInset);
        float ax = 0, ay = 0, bx = 0, by = 0;
        switch (*hinge) {
            case HingeSide::PlusY: ax = -hx + in, bx = hx - in, ay = by = hy + mid; break;
            case HingeSide::MinusY: ax = -hx + in, bx = hx - in, ay = by = -hy - mid; break;
            case HingeSide::PlusX: ax = bx = hx + mid, ay = -hy + in, by = hy - in; break;
            case HingeSide::MinusX: ax = bx = -hx - mid, ay = -hy + in, by = hy - in; break;
        }
        marks.push_back({kHingeMarkRgb, bar(ax, ay, bx, by, static_cast<float>(kHingeBarWidth)), true, true});
        const float reach = words(word("Hinge", font), *hinge,
                                  static_cast<float>(kHingeBarGap + kHingeBarWidth + kPlateMarkGap), kHingeMarkRgb);
        if (*hinge == HingeSide::MinusY) front_out = reach + static_cast<float>(kPlateMarkGap);
    }
    words(word("Front", font), HingeSide::MinusY, front_out, kFrontMarkRgb);
    return marks;
}

}  // namespace gui
