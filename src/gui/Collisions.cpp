// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "Collisions.h"

#include <algorithm>

#include "Format.h"
#include "ops/MeshOps.h"

namespace gui {

int CollisionReport::overlapping() const {
    int n = 0;
    for (const CollisionPair& p : problems) n += p.overlaps ? 1 : 0;
    return n;
}

CollisionReport checkCollisions(const Document& doc, double min_gap, const fruit::JobControl& ctl) {
    CollisionReport rep;
    rep.revision = doc.revision();
    rep.min_gap = min_gap;
    rep.parts = static_cast<int>(doc.partCount());
    const auto& parts = doc.parts();
    const std::size_t n = parts.size();
    // Whether two parts come near enough to look at: their boxes, grown by the gap, meet.
    const auto closeBy = [&](std::size_t i, std::size_t j) {
        fruit::BBox3 a = parts[i].box();
        a.min = a.min - fruit::Vec3{min_gap, min_gap, min_gap};
        a.max = a.max + fruit::Vec3{min_gap, min_gap, min_gap};
        return a.overlaps(parts[j].box());
    };
    // The bar by the work each step asks for, in triangles: making each part a solid, then each pair near enough to
    // look at, which takes about twice as long as making both (measured on a mold of 330,000 triangles, its lid
    // and a nut); a pair far apart is nothing to do. (Each part had an equal stretch: a job's mold took nearly all
    // the time at 7 % of the bar.)
    std::vector<double> work;
    for (std::size_t i = 0; i < n; ++i) work.push_back(static_cast<double>(parts[i].placed().faceCount()) + 1);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = i + 1; j < n; ++j)
            work.push_back(closeBy(i, j) ? 2.0 * (work[i] + work[j]) : 0.0);
    const std::vector<fruit::JobControl> bar = ctl.steps(work);
    std::vector<fruit::ops::Solid> solids(n);
    std::vector<bool> usable(n, false);
    for (std::size_t i = 0; i < n; ++i) {
        bar[i].step("collisions", 0);
        solids[i] = fruit::ops::Solid(parts[i].placed(), bar[i]);
        usable[i] = solids[i].valid();
        if (!usable[i]) {
            std::string why = solids[i].message();
            if (why.empty()) why = "is not a closed solid";
            rep.not_checked.push_back({parts[i].id(), why});
        }
    }
    std::size_t at = n;  // the pair's step
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = i + 1; j < n; ++j, ++at) {
            bar[at].step("collisions", 0);
            if (!usable[i] || !usable[j]) continue;
            ++rep.pairs_checked;
            if (!closeBy(i, j)) continue;  // far apart by their boxes: nothing to look at
            const fruit::ops::CollisionResult c = fruit::ops::checkCollision(solids[i], solids[j], 1e-3, min_gap);
            if (!c.ok) {
                rep.not_checked.push_back({parts[j].id(), c.message});
                continue;
            }
            if (c.overlaps) rep.problems.push_back({parts[i].id(), parts[j].id(), true, c.overlap_volume, 0});
            else if (c.gap >= 0 && c.gap < min_gap) rep.problems.push_back({parts[i].id(), parts[j].id(), false, 0, c.gap});
        }
    }
    return rep;
}

std::string describePair(const CollisionPair& p) {
    if (p.overlaps) return strf("overlap by %.1f mm³", p.overlap_mm3);
    if (p.gap < 0.05) return "touch";
    return strf("are %.1f mm apart", p.gap);
}

}  // namespace gui
