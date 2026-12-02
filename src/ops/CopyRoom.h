// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#pragma once
// Room for copies (Duplicate): where copies of one part can go on the plate
// while every part stays where it is.
//
// Each part is seen from above as a convex outline, and its raft as a convex
// outline grown by a reach. A copy is the part moved, never turned, by whole
// steps from where it stands. It may go where its outline is `gap` or more
// from every other outline (the part's own and the copies' before it too),
// its raft overlaps no other raft, its rectangle keeps `edge_margin` from the
// plate's edge and its raft stays on the plate. Every test is exact (the
// room each part leaves is worked out from the outlines, not drawn on a
// grid): only the spots tried are a step apart, lined up with the part.
//
// Several ways of filling the room are tried: the free spot nearest the
// part first (front to back counting double, so copies go side by side
// along the plate before they start a row in front or behind), and rows and
// columns from each corner of the plate. The way that fits the most copies
// wins, then the one whose copies are nearest the part. Deterministic.

#include <cstddef>
#include <vector>

#include "geometry/Vec.h"

namespace fruit::ops {

// A part as it stands, seen from above (printer coordinates, mm).
struct CopyShape {
    std::vector<Vec2> outline;  // convex, counter-clockwise: what it covers
    std::vector<Vec2> raft;     // convex, counter-clockwise: its raft is this grown by `raft_reach`
    double raft_reach = 0;      // mm (a part flat on the plate: `raft` is its outline, reach 0)
};

struct CopyOptions {
    double plate_width = 0, plate_depth = 0;  // X, Y, mm
    double edge_margin = 0;  // least distance from a copy's rectangle to the plate's edge, mm
    double gap = 5;          // least distance between two outlines, mm
    double step = 0.25;      // copies stand a whole number of steps from the part, mm
};

struct CopySpots {
    std::vector<Vec2> moves;  // each copy: how far it is from the part (add it to Placement::offset), in the order made
    // When fewer fit than were asked for, what would make room:
    bool two_fit_alone = false;  // two of it fit on the plate with nothing else on it
    bool fit_if_moved = false;   // it and a copy fit among the other parts, were it to move
};

// Up to `count` copies of parts[self] among `parts` (which it is one of).
CopySpots copySpots(const std::vector<CopyShape>& parts, std::size_t self, int count, const CopyOptions& options);

// The convex hull of `pts`, counter-clockwise, no point twice.
std::vector<Vec2> convexHull(std::vector<Vec2> pts);

}  // namespace fruit::ops
