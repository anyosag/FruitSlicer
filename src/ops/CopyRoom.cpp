// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "ops/CopyRoom.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

namespace fruit::ops {

std::vector<Vec2> convexHull(std::vector<Vec2> pts) {
    std::sort(pts.begin(), pts.end(), [](const Vec2& a, const Vec2& b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    if (pts.size() < 3) return pts;
    std::vector<Vec2> h(2 * pts.size());
    std::size_t k = 0;
    for (const Vec2& p : pts) {
        while (k >= 2 && cross(h[k - 1] - h[k - 2], p - h[k - 2]) <= 0) --k;
        h[k++] = p;
    }
    for (std::size_t i = pts.size() - 1, t = k + 1; i-- > 0;) {
        while (k >= t && cross(h[k - 1] - h[k - 2], pts[i] - h[k - 2]) <= 0) --k;
        h[k++] = pts[i];
    }
    h.resize(k - 1);
    return h;
}

namespace {

using Poly = std::vector<Vec2>;

constexpr double kInf = std::numeric_limits<double>::infinity();

// Three corners or more: a point or a segment (a part that is a line seen
// from above) becomes a sliver round it.
Poly solid(const Poly& p) {
    if (p.size() >= 3 || p.empty()) return p;
    constexpr double e = 1e-6;
    if (p.size() == 1) return {p[0] + Vec2{-e, -e}, p[0] + Vec2{e, -e}, p[0] + Vec2{e, e}, p[0] + Vec2{-e, e}};
    const Vec2 d = normalized(p[1] - p[0]) * e, n{-d.y, d.x};
    return convexHull({p[0] - d - n, p[1] + d - n, p[1] + d + n, p[0] - d + n});
}

Poly negated(Poly p) {
    for (Vec2& q : p) q = -q;
    return p;
}

// The Minkowski sum of two convex polygons (counter-clockwise, three corners
// or more): every point of one plus every point of the other.
Poly minkowski(Poly P, Poly Q) {
    const auto lowestFirst = [](Poly& p) {
        std::size_t at = 0;
        for (std::size_t i = 1; i < p.size(); ++i)
            if (p[i].y < p[at].y || (p[i].y == p[at].y && p[i].x < p[at].x)) at = i;
        std::rotate(p.begin(), p.begin() + static_cast<std::ptrdiff_t>(at), p.end());
    };
    lowestFirst(P);
    lowestFirst(Q);
    const std::size_t n = P.size(), m = Q.size();
    P.push_back(P[0]);
    P.push_back(P[1]);
    Q.push_back(Q[0]);
    Q.push_back(Q[1]);
    Poly out;
    std::size_t i = 0, j = 0;
    while (i < n || j < m) {
        out.push_back(P[i] + Q[j]);
        if (i == n) {
            ++j;
            continue;
        }
        if (j == m) {
            ++i;
            continue;
        }
        const double c = cross(P[i + 1] - P[i], Q[j + 1] - Q[j]);
        if (c >= 0) ++i;
        if (c <= 0) ++j;
    }
    return out;
}

// Where the line at height `y` crosses `p` grown by `r` (convex, so one
// range, lo to hi). False when it misses, or only runs along its top or
// bottom: what is inside is strictly between lo and hi on a line strictly
// between those. The grown polygon is the polygon, a disk at each corner
// and a band along each edge: the range runs from the least to the greatest
// crossing of any of them.
bool rowRange(const Poly& p, double r, double y, double& lo, double& hi) {
    lo = kInf;
    hi = -kInf;
    double y0 = kInf, y1 = -kInf;
    for (const Vec2& q : p) y0 = std::min(y0, q.y), y1 = std::max(y1, q.y);
    constexpr double e = 1e-9;  // a copy exactly `gap` in front or behind may stand, as one beside it may
    if (y <= y0 - r + e || y >= y1 + r - e) return false;
    const auto edge = [&](const Vec2& a, const Vec2& b) {
        if ((a.y > y && b.y > y) || (a.y < y && b.y < y)) return;
        if (a.y == b.y) {
            lo = std::min({lo, a.x, b.x});
            hi = std::max({hi, a.x, b.x});
            return;
        }
        const double x = a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y);
        lo = std::min(lo, x);
        hi = std::max(hi, x);
    };
    const std::size_t n = p.size();
    for (std::size_t k = 0; k < n; ++k) {
        const Vec2& a = p[k];
        const Vec2& b = p[(k + 1) % n];
        edge(a, b);
        if (r <= 0) continue;
        const double dy = y - a.y;
        if (std::abs(dy) <= r) {
            const double w = std::sqrt(std::max(0.0, r * r - dy * dy));
            lo = std::min(lo, a.x - w);
            hi = std::max(hi, a.x + w);
        }
        const double len = norm(b - a);
        if (len <= 0) continue;
        const Vec2 out{(b.y - a.y) / len * r, -(b.x - a.x) / len * r};  // outwards: the polygon turns counter-clockwise
        edge(a + out, b + out);
        edge(a, a + out);
        edge(b, b + out);
    }
    return lo <= hi;
}

// The spots a copy may stand at: (i0 + i, j0 + j) steps from the part, for
// i < W, j < H. A spot is taken when a copy there would come too near
// something.
struct Room {
    int i0 = 0, j0 = 0, W = 0, H = 0;
    double step = 0.25;
    std::vector<std::uint8_t> free;  // [j * W + i]: 1 = a copy may stand there

    // Takes every spot strictly inside `p` grown by `r`, `p` moved by `at`.
    void take(const Poly& p, double r, Vec2 at) {
        if (p.empty()) return;
        double y0 = kInf, y1 = -kInf;
        for (const Vec2& q : p) y0 = std::min(y0, q.y), y1 = std::max(y1, q.y);
        const int ja = std::max(0, static_cast<int>(std::floor((y0 + at.y - r) / step)) - j0);
        const int jb = std::min(H - 1, static_cast<int>(std::ceil((y1 + at.y + r) / step)) - j0);
        for (int j = ja; j <= jb; ++j) {
            double lo = 0, hi = 0;
            if (rowRange(p, r, (j0 + j) * step - at.y, lo, hi)) takeRow(j, lo + at.x, hi + at.x);
        }
    }
    // Takes the spots in row j strictly between lo and hi (mm from the part).
    void takeRow(int j, double lo, double hi) {
        constexpr double e = 1e-9;  // a copy exactly `gap` away is as near as it may be, and may stand
        const int a = std::max(0, static_cast<int>(std::floor((lo + e) / step)) + 1 - i0);
        const int b = std::min(W - 1, static_cast<int>(std::ceil((hi - e) / step)) - 1 - i0);
        if (a <= b) std::fill(free.begin() + static_cast<std::ptrdiff_t>(j) * W + a, free.begin() + static_cast<std::ptrdiff_t>(j) * W + b + 1, std::uint8_t{0});
    }
};

// The room one copy takes from the others, as spots from where it stands:
// for each row from -half to half, the ranges of spots (one or two).
struct Stencil {
    int half = 0;
    std::vector<std::vector<std::array<int, 2>>> rows;  // rows[dj + half]
};

// Up to `n` copies onto `room`, one at a time. `way` 0: the free spot nearest
// the part's own spot (si, sj), front to back counting double; on a tie the
// one further right, then further forward. 1 to 4: rows from the back left,
// back right, front left, front right corner; 5 to 8: columns from those corners.
struct Fill {
    std::vector<std::array<int, 2>> spots;
    double near = 0;  // the copies' distances from the part added up (steps, front to back counting double)
};

void stamp(Room& room, const Stencil& s, int i, int j) {
    for (int dj = -s.half; dj <= s.half; ++dj) {
        const int y = j + dj;
        if (y < 0 || y >= room.H) continue;
        for (const auto& [a, b] : s.rows[static_cast<std::size_t>(dj + s.half)]) {
            const int x0 = std::max(0, i + a), x1 = std::min(room.W - 1, i + b);
            if (x0 <= x1)
                std::fill(room.free.begin() + static_cast<std::ptrdiff_t>(y) * room.W + x0,
                          room.free.begin() + static_cast<std::ptrdiff_t>(y) * room.W + x1 + 1, std::uint8_t{0});
        }
    }
}

Fill fill(Room room, const Stencil& s, int si, int sj, int way, int n) {
    Fill f;
    const int W = room.W, H = room.H;
    const auto dist2 = [&](int i, int j) {
        const long long dx = i - si, dy = j - sj;
        return dx * dx + 4 * dy * dy;
    };
    for (int k = 0; k < n; ++k) {
        int bi = -1, bj = -1;
        if (way == 0) {
            long long best = 0;
            for (int j = 0; j < H; ++j)
                for (int i = 0; i < W; ++i) {
                    if (!room.free[static_cast<std::size_t>(j) * W + i]) continue;
                    const long long d = dist2(i, j);
                    if (bi < 0 || d < best || (d == best && (i > bi || (i == bi && j < bj)))) {
                        best = d;
                        bi = i;
                        bj = j;
                    }
                }
        } else {
            const int corner = (way - 1) % 4;
            const bool back = corner <= 1, from_left = corner == 0 || corner == 2, rows = way <= 4;
            const int outer = rows ? H : W, inner = rows ? W : H;
            for (int a = 0; a < outer && bi < 0; ++a)
                for (int c = 0; c < inner; ++c) {
                    const int line = rows ? (back ? H - 1 - a : a) : (from_left ? a : W - 1 - a);  // the row (column) filled
                    const int along = rows ? (from_left ? c : W - 1 - c) : (back ? H - 1 - c : c);
                    const int i = rows ? along : line, j = rows ? line : along;
                    if (room.free[static_cast<std::size_t>(j) * W + i]) {
                        bi = i;
                        bj = j;
                        break;
                    }
                }
        }
        if (bi < 0) break;
        stamp(room, s, bi, bj);
        f.spots.push_back({bi, bj});
        f.near += std::sqrt(static_cast<double>(dist2(bi, bj)));
    }
    return f;
}

// The most copies any way fits (on a tie the nearest, then the earlier way).
Fill bestFill(const Room& room, const Stencil& s, int si, int sj, int n) {
    Fill best;
    for (int way = 0; way <= 8; ++way) {
        Fill f = fill(room, s, si, sj, way, n);
        if (way == 0 || f.spots.size() > best.spots.size() ||
            (f.spots.size() == best.spots.size() && f.near < best.near - 1e-9))
            best = std::move(f);
    }
    return best;
}

}  // namespace

CopySpots copySpots(const std::vector<CopyShape>& parts, std::size_t self, int count, const CopyOptions& o) {
    CopySpots out;
    if (self >= parts.size() || count <= 0 || parts[self].outline.empty()) return out;
    const double step = std::max(0.01, o.step), gap = std::max(0.0, o.gap);
    const Poly S = solid(parts[self].outline);
    const Poly SR = solid(parts[self].raft.empty() ? parts[self].outline : parts[self].raft);
    const double sr = std::max(0.0, parts[self].raft_reach);

    // Where a copy may stand: its rectangle inside the margin, its raft on the plate.
    double x0 = kInf, x1 = -kInf, y0 = kInf, y1 = -kInf, rx0 = kInf, rx1 = -kInf, ry0 = kInf, ry1 = -kInf;
    for (const Vec2& q : S) x0 = std::min(x0, q.x), x1 = std::max(x1, q.x), y0 = std::min(y0, q.y), y1 = std::max(y1, q.y);
    for (const Vec2& q : SR) rx0 = std::min(rx0, q.x), rx1 = std::max(rx1, q.x), ry0 = std::min(ry0, q.y), ry1 = std::max(ry1, q.y);
    const double hw = o.plate_width / 2, hd = o.plate_depth / 2, m = o.edge_margin;
    const double tx0 = std::max(-hw + m - x0, -hw - (rx0 - sr)), tx1 = std::min(hw - m - x1, hw - (rx1 + sr));
    const double ty0 = std::max(-hd + m - y0, -hd - (ry0 - sr)), ty1 = std::min(hd - m - y1, hd - (ry1 + sr));
    Room room;
    room.step = step;
    room.i0 = static_cast<int>(std::ceil(tx0 / step - 1e-9));
    room.j0 = static_cast<int>(std::ceil(ty0 / step - 1e-9));
    room.W = static_cast<int>(std::floor(tx1 / step + 1e-9)) - room.i0 + 1;
    room.H = static_cast<int>(std::floor(ty1 / step + 1e-9)) - room.j0 + 1;
    if (room.W <= 0 || room.H <= 0) return out;  // not even one fits on the plate
    room.free.assign(static_cast<std::size_t>(room.W) * room.H, 1);
    const int si = -room.i0, sj = -room.j0;  // the part's own spot (maybe off the plate)

    // What a copy takes from the next one: outlines `gap` apart, rafts clear.
    const Poly D = minkowski(S, negated(S)), DR = minkowski(SR, negated(SR));
    Stencil st;
    {
        double h = 0;
        for (const Vec2& q : D) h = std::max(h, std::abs(q.y) + gap);
        for (const Vec2& q : DR) h = std::max(h, std::abs(q.y) + 2 * sr);
        st.half = static_cast<int>(std::ceil(h / step));
        st.rows.resize(static_cast<std::size_t>(2 * st.half + 1));
        constexpr double e = 1e-9;
        for (int dj = -st.half; dj <= st.half; ++dj) {
            auto& row = st.rows[static_cast<std::size_t>(dj + st.half)];
            const auto add = [&](const Poly& p, double r) {
                double lo = 0, hi = 0;
                if (!rowRange(p, r, dj * step, lo, hi)) return;
                const int a = static_cast<int>(std::floor((lo + e) / step)) + 1, b = static_cast<int>(std::ceil((hi - e) / step)) - 1;
                if (a <= b) row.push_back({a, b});
            };
            add(D, gap);
            add(DR, 2 * sr);
        }
    }
    // The other parts as they stand, then the part itself.
    Room others = room;
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k == self || parts[k].outline.empty()) continue;
        const Poly H = solid(parts[k].outline);
        const Poly HR = solid(parts[k].raft.empty() ? parts[k].outline : parts[k].raft);
        others.take(minkowski(H, negated(S)), gap, {0, 0});
        others.take(minkowski(HR, negated(SR)), std::max(0.0, parts[k].raft_reach) + sr, {0, 0});
    }
    Room all = others;
    stamp(all, st, si, sj);

    const Fill f = bestFill(all, st, si, sj, count);
    for (const auto& [i, j] : f.spots) out.moves.push_back({(room.i0 + i) * step, (room.j0 + j) * step});
    if (static_cast<int>(out.moves.size()) < count) {
        out.two_fit_alone = bestFill(room, st, si, sj, 2).spots.size() == 2;
        out.fit_if_moved = out.two_fit_alone && bestFill(others, st, si, sj, 2).spots.size() == 2;
    }
    return out;
}

}  // namespace fruit::ops
