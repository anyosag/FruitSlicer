// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "PartsTools.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>

#include "Arranging.h"
#include "Format.h"
#include "mesh/ModelLoad.h"
#include "Supports.h"
#include "ops/Arrange.h"
#include "ops/MeshOps.h"
#include "ops/CopyRoom.h"
#include "ops/Nest.h"

namespace gui {

std::string plural(int n, const char* one, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

std::string namesOf(const std::vector<std::string>& v) {
    std::string s;
    for (std::size_t i = 0; i < v.size(); ++i) s += (i ? (i + 1 == v.size() ? " and " : ", ") : "") + v[i];
    return s;
}

namespace {

fruit::Vec2 centreOf(const fruit::BBox2& b) { return b.center(); }

// A placement for a mesh that is already in printer coordinates (joined
// parts): it stays where it is, at the job's lift.
fruit::Placement inPlace(const fruit::TriangleMesh& mesh, const fruit::Placement& job) {
    fruit::Placement p;
    p.elevation = job.elevation;
    p.on_plate = job.on_plate;
    const fruit::BBox3 b = mesh.bbox();
    if (!b.empty()) p.offset = {b.center().x, b.center().y};
    return p;
}

}  // namespace

std::string numberedName(const std::string& base_in, const std::vector<std::string>& taken) {
    std::string base = base_in;
    const std::size_t sp = base.find_last_of(' ');
    if (sp != std::string::npos && sp + 1 < base.size() &&
        std::all_of(base.begin() + static_cast<std::ptrdiff_t>(sp) + 1, base.end(),
                    [](unsigned char c) { return std::isdigit(c) != 0; }))
        base.erase(sp);
    const auto used = [&](const std::string& n) { return std::find(taken.begin(), taken.end(), n) != taken.end(); };
    for (int i = 2;; ++i) {
        const std::string n = base + " " + std::to_string(i);
        if (!used(n)) return n;
    }
}

ToolReport duplicatePart(const Document& doc, PartsEdit& e, int copies, double gap) {
    ToolReport r;
    copies = std::clamp(copies, 1, kMaxCopies);
    r.wanted = copies;
    const Part& src = doc.part();
    gap = std::max(0.0, gap);
    // Every part as it stands, seen from above: its outline, and its raft
    // (where its supports' feet are, when they were made for the job as it
    // is; else as far as a raft reaches past its outline).
    bool fresh = false;
    const std::vector<fruit::ops::NestPart> above = partsFromAbove(doc, fresh);
    std::vector<fruit::ops::CopyShape> shapes;
    for (std::size_t i = 0; i < above.size(); ++i) {
        fruit::ops::CopyShape s;
        s.outline = doc.parts()[i].footprint();
        if (above[i].disks.empty()) {
            s.raft = s.outline;
            s.raft_reach = above[i].grow;  // 0 flat on the plate
        } else {
            std::vector<fruit::Vec2> pts = s.outline;
            for (const fruit::ops::NestDisk& d : above[i].disks) {
                pts.push_back(d.at);
                s.raft_reach = std::max(s.raft_reach, d.radius);
            }
            s.raft = fruit::ops::convexHull(std::move(pts));
        }
        shapes.push_back(std::move(s));
    }
    fruit::ops::CopyOptions o;
    o.plate_width = doc.printer.build_x;
    o.plate_depth = doc.printer.build_y;
    o.edge_margin = fruit::plateMargin(src.placement());
    o.gap = gap;
    const int self = doc.partIndex(src.id());
    const fruit::ops::CopySpots room =
        self < 0 ? fruit::ops::CopySpots{} : fruit::ops::copySpots(shapes, static_cast<std::size_t>(self), copies, o);
    std::vector<std::string> names;
    for (const Part& p : doc.parts()) names.push_back(p.name());
    int last = -1;
    for (const fruit::Vec2& d : room.moves) {
        NewPart n{numberedName(src.name(), names), src.path(), src.shared(), src.placement()};
        n.placement.offset = src.placement().offset + d;
        names.push_back(n.name);
        last = e.add(std::move(n));
        ++r.done;
    }
    if (last >= 0) e.selected = last;
    r.changed = r.done > 0;
    const std::string gap_words = strf("%g mm", gap);
    if (r.done == r.wanted)
        r.message = r.wanted == 1 ? "Made 1 copy. The other parts did not move."
                                  : "Made " + std::to_string(r.done) + " copies. The other parts did not move.";
    else if (r.done > 0)
        r.message = "Made " + std::to_string(r.done) + " of " + std::to_string(r.wanted) +
                    " copies: there is no clear spot left on the plate for the other " +
                    std::to_string(r.wanted - r.done) +
                    ". The other parts did not move. Arrange may make room for more, because it moves them.";
    else if (!src.fit().fits_centred)
        r.message = "No copy fitted: " + src.name() + " is bigger than the plate.";
    else if (!room.two_fit_alone)
        r.message = "No copy fitted: the plate is too small for two of " + src.name() + " (" +
                    dims2(src.fit().size.x, src.fit().size.y) + " each, " + gap_words + " apart).";
    else if (room.fit_if_moved)
        r.message = "No copy fitted beside " + src.name() + " where it stands. There is room on the plate for it and "
                    "a copy: move it to one side first, then make the copy.";
    else
        r.message = "No copy fitted: no clear spot on the plate is big enough for one (" +
                    dims2(src.fit().size.x, src.fit().size.y) + ", " + gap_words +
                    " from the other parts). The other parts did not move. Arrange may make room, because it moves them.";
    return r;
}

ToolReport arrangeParts(const Document& doc, PartsEdit& e, double gap, bool turn) {
    ToolReport r;
    r.wanted = static_cast<int>(doc.partCount());
    gap = std::max(0.0, gap);
    double margin = 0;
    for (const Part& p : doc.parts()) margin = std::max(margin, fruit::plateMargin(p.placement()));
    // The room is between their rafts: a raft reaches past a part's outline
    // by half a support's foot and as far as the raft reaches past it (raftPastFoot).
    const fruit::TreeConfig tc = treeConfig(doc.supports.choices);
    const double reach = tc.base_diameter / 2 + fruit::raftPastFoot(tc);
    // Three ways, the first that fits them all (else the one that fits the
    // most, the earlier on a tie): as they are; each turned about the
    // vertical to where it takes the least room, its long side along X; and
    // that with a quarter turn more where the packer finds it fits better.
    // Arranging again finds the first one fits as they are now, with the
    // same layout: nothing changes.
    struct Plan {
        std::vector<fruit::ops::Footprint> fps;
        std::vector<double> turns;  // degrees about the vertical, before the packer's quarter turn
        fruit::ops::ArrangeResult a;
        std::size_t placed = 0;
    };
    auto plan = [&](int way) {
        Plan pl;
        for (const Part& p : doc.parts()) {
            fruit::ops::Turn t;
            if (way > 0) {
                t = fruit::ops::smallestTurn(p.footprint());
                if (t.size.width < t.size.depth) {
                    t.degrees += 90;
                    std::swap(t.size.width, t.size.depth);
                }
            } else {
                const fruit::BBox2 b = p.footprintBox();
                t.size = {b.size().x, b.size().y};
            }
            if (!p.placement().on_plate) t.size = {t.size.width + 2 * reach, t.size.depth + 2 * reach};
            pl.fps.push_back(t.size);
            pl.turns.push_back(t.degrees);
        }
        fruit::ops::ArrangeOptions o;
        o.plate_width = doc.printer.build_x;
        o.plate_depth = doc.printer.build_y;
        o.gap = gap;
        o.edge_margin = margin;
        o.allow_rotate = way == 2;
        pl.a = fruit::ops::arrange(pl.fps, o);
        pl.placed = pl.a.parts.size() - pl.a.not_placed.size();
        return pl;
    };
    Plan best = plan(0);
    for (int way = 1; turn && way <= 2 && best.placed < doc.partCount(); ++way) {
        Plan next = plan(way);
        if (next.placed > best.placed) best = std::move(next);
    }
    const std::vector<fruit::ops::Footprint>& fps = best.fps;
    const std::vector<double>& turns = best.turns;
    const fruit::ops::ArrangeResult& a = best.a;
    // Centre the layout on the plate.
    fruit::BBox2 all;
    for (std::size_t i = 0; i < a.parts.size(); ++i) {
        if (!a.parts[i].placed) continue;
        const bool q = a.parts[i].rotated;
        const fruit::Vec2 h{(q ? fps[i].depth : fps[i].width) / 2, (q ? fps[i].width : fps[i].depth) / 2};
        all.extend(a.parts[i].centre - h);
        all.extend(a.parts[i].centre + h);
    }
    const fruit::Vec2 shift = all.empty() ? fruit::Vec2{0, 0} : fruit::Vec2{0, 0} - centreOf(all);
    std::vector<std::string> left_out;
    int turned = 0;
    for (std::size_t i = 0; i < a.parts.size(); ++i) {
        const Part& p = doc.parts()[i];
        if (!a.parts[i].placed) {
            left_out.push_back(p.name());
            continue;
        }
        PartState* s = e.find(p.id());
        if (!s) continue;
        // About the vertical only: Z is the last of the placement's turns, so
        // adding to it turns the part as it stands. Its rectangle is the same
        // half a turn round, so the smaller of the two turns (none at all when
        // it is laid out like this already).
        const double d = std::remainder(turns[i] + (a.parts[i].rotated ? 90.0 : 0.0), 180.0);
        if (std::abs(d) > 1e-6) {
            s->placement.rotation_deg.z = std::remainder(s->placement.rotation_deg.z + d, 360.0);
            r.changed = true;
            ++turned;
        }
        // Less than a thousandth of a millimetre is where it is already.
        const fruit::Vec2 c = a.parts[i].centre + shift;
        if (std::abs(s->placement.offset.x - c.x) > 1e-3 || std::abs(s->placement.offset.y - c.y) > 1e-3) {
            s->placement.offset = c;
            r.changed = true;
        }
        ++r.done;
    }
    const std::string turned_words =
        turned == 0 ? "" : turned == 1 ? " 1 was turned to fit." : " " + std::to_string(turned) + " were turned to fit.";
    if (left_out.empty()) {
        r.message = r.changed ? "All " + plural(r.wanted, "part", "parts") + " fit, " + strf("%g", gap) + " mm apart." +
                                    turned_words
                              : "They are laid out like this already.";
    } else {
        r.message = std::to_string(r.done) + " of " + std::to_string(r.wanted) + " parts fit. " +
                    namesOf(left_out) + (left_out.size() == 1 ? " has" : " have") +
                    " no room and stay" + (left_out.size() == 1 ? "s" : "") + " where " +
                    (left_out.size() == 1 ? "it is" : "they are") + ", so may overlap another part." + turned_words;
    }
    return r;
}

int shellsOf(const Part& part) {
    static std::map<int, int> cache;  // by geometry id: a mesh never changes
    const auto it = cache.find(part.geometryId());
    if (it != cache.end()) return it->second;
    const int n = fruit::ops::countPieces(part.mesh());
    if (cache.size() > 256) cache.clear();
    cache[part.geometryId()] = n;
    return n;
}

ToolReport splitPart(const Document& doc, PartsEdit& e, int part_id) {
    ToolReport r;
    const Part* src = doc.findPart(part_id);
    if (!src) {
        r.message = "That part is not on the plate.";
        return r;
    }
    const int n = shellsOf(*src);
    r.wanted = n;
    if (n < 2) {
        r.message = "It is one shell: there is nothing to split.";
        return r;
    }
    if (n > kMaxPieces) {
        r.message = "It has " + std::to_string(n) + " shells: too many to make into parts (the most is " +
                    std::to_string(kMaxPieces) + ").";
        return r;
    }
    std::vector<fruit::TriangleMesh> pieces = fruit::ops::splitShells(src->mesh());
    if (pieces.size() < 2) {
        r.message = "It is one shell: there is nothing to split.";
        return r;
    }
    std::vector<std::string> names;
    for (const Part& p : doc.parts())
        if (p.id() != part_id) names.push_back(p.name());
    const std::string base = src->name();
    int hand_made = 0;
    for (const TipEdit& t : doc.supports.edits) hand_made += t.part == part_id;
    for (const fruit::DrainHole& h : doc.hollow.manual) hand_made += h.part == part_id;
    e.remove(part_id);
    int first = -1;
    for (std::size_t i = 0; i < pieces.size(); ++i) {
        // Each piece stands where it was: its middle where it was in the plate's XY.
        fruit::BBox3 b;
        for (const fruit::Vec3& v : pieces[i].vertices) b.extend(src->transform().apply(v));
        NewPart n2;
        n2.name = base + " " + std::to_string(i + 1);
        if (std::find(names.begin(), names.end(), n2.name) != names.end()) n2.name = numberedName(n2.name, names);
        names.push_back(n2.name);
        n2.model = makePartModel(fruit::prepareModel(std::move(pieces[i]), false));  // no file: made in the app
        n2.placement = src->placement();
        if (!b.empty()) n2.placement.offset = {b.center().x, b.center().y};
        const int id = e.add(std::move(n2));
        if (first < 0) first = id;
        ++r.done;
    }
    e.selected = first;
    r.changed = true;
    r.message = "Split into " + std::to_string(r.done) + " parts, each where it was. Each part now stands at the job's height.";
    if (hand_made > 0)
        r.message += " Tips and drain holes you placed by hand on it are not kept.";
    return r;
}

namespace {

std::vector<const Part*> partsIn(const Document& doc, const std::vector<int>& ids) {
    std::vector<const Part*> chosen;
    for (const Part& p : doc.parts())
        if (std::find(ids.begin(), ids.end(), p.id()) != ids.end()) chosen.push_back(&p);
    return chosen;
}

// The parts `chosen` become one part holding `joined` (their meshes appended,
// or fused): Merge's edit, after the joining.
ToolReport joinAsOne(const Document& doc, PartsEdit& e, const std::vector<const Part*>& chosen,
                     fruit::TriangleMesh joined, bool fuse, ToolReport r) {
    const int pieces = fruit::ops::countPieces(joined);
    // Fusing joins every shell that meets another (overlapping or touching) into one; a part may have
    // several shells of its own, so fewer pieces than all the parts' shells is what tells it happened.
    int shells_before = 0;
    for (const Part* p : chosen) shells_before += shellsOf(*p);
    const std::string name = chosen.front()->name();
    const fruit::Placement place = inPlace(joined, chosen.front()->placement());
    for (const Part* p : chosen) e.remove(p->id());
    // Made in the app: it has no file of its own (finding one part's file again must not bring that back).
    const int id = e.add(NewPart{name, "", makePartModel(fruit::prepareModel(std::move(joined), false)), place});
    e.selected = id;
    r.changed = true;
    r.done = r.wanted;
    if (!fuse) {
        r.message = "Joined " + std::to_string(r.wanted) + " parts as one part, " + name + ". The shells are as they were.";
    } else if (pieces >= shells_before) {
        r.message = "Joined " + std::to_string(r.wanted) + " parts as one part. None of them overlapped or touched, so "
                    "nothing was fused: it still has " + std::to_string(pieces) + " shells.";
    } else {
        r.message = "Fused " + std::to_string(r.wanted) + " parts into one part, " + name + ". It has " +
                    std::to_string(pieces) + (pieces == 1 ? " shell." : " shells.");
    }
    int hand_made = 0;
    for (const Part* p : chosen) {
        for (const TipEdit& t : doc.supports.edits) hand_made += t.part == p->id();
        for (const fruit::DrainHole& h : doc.hollow.manual) hand_made += h.part == p->id();
    }
    if (hand_made > 0) r.message += " Tips and drain holes you placed by hand are not kept.";
    return r;
}

}  // namespace

FuseResult fuseMeshes(const std::vector<std::pair<std::string, fruit::TriangleMesh>>& meshes,
                      const fruit::JobControl& ctl) {
    FuseResult r;
    fruit::ops::Solid sum;
    bool first = true;
    for (const auto& [name, mesh] : meshes) {
        ctl.check();
        fruit::ops::Solid s(mesh);
        if (!s.valid()) {
            r.message = "Can't fuse: " + name + " " + s.message() + ". Join as one part works with any mesh.";
            return r;
        }
        if (first) {
            sum = s;
            first = false;
        } else {
            sum = fruit::ops::unite(sum, s);
            if (!sum.valid()) {
                r.message = "Can't fuse " + name + " with the others: " + sum.message();
                return r;
            }
        }
    }
    ctl.check();
    r.mesh = sum.toMesh();
    if (r.mesh.faces.empty()) {
        r.message = "Fusing left nothing.";
        return r;
    }
    r.ok = true;
    return r;
}

ToolReport mergeParts(const Document& doc, PartsEdit& e, const std::vector<int>& ids, bool fuse) {
    ToolReport r;
    const std::vector<const Part*> chosen = partsIn(doc, ids);
    r.wanted = static_cast<int>(chosen.size());
    if (chosen.size() < 2) {
        r.message = "Pick at least two parts.";
        return r;
    }
    fruit::TriangleMesh joined;
    if (!fuse) {
        for (const Part* p : chosen) joined.append(p->placed());
    } else {
        std::vector<std::pair<std::string, fruit::TriangleMesh>> meshes;
        for (const Part* p : chosen) meshes.emplace_back(p->name(), p->placed());
        FuseResult f = fuseMeshes(meshes, fruit::JobControl::none());
        if (!f.ok) {
            r.message = f.message;
            return r;
        }
        joined = std::move(f.mesh);
    }
    return joinAsOne(doc, e, chosen, std::move(joined), fuse, r);
}

ToolReport mergeFused(const Document& doc, PartsEdit& e, const std::vector<int>& ids, fruit::TriangleMesh fused) {
    ToolReport r;
    const std::vector<const Part*> chosen = partsIn(doc, ids);
    r.wanted = static_cast<int>(chosen.size());
    if (chosen.size() != ids.size() || chosen.size() < 2) {
        r.message = "The parts changed while they were being fused, so nothing was changed. Try it again.";
        return r;
    }
    return joinAsOne(doc, e, chosen, std::move(fused), true, r);
}

}  // namespace gui
