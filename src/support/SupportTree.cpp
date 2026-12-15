// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "support/SupportTree.h"
#include "support/DetailMap.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <numeric>
#include <queue>
#include <set>
#include <sstream>

#include "core/Parallel.h"
#include "mesh/Primitives.h"
#include "ops/MeshOps.h"

namespace fruit {

double shaftDiameterFor(double tip_d) { return tip_d <= 0.3 ? 0.8 : (tip_d <= 0.45 ? 1.0 : 1.2); }

namespace {

double shaftFor(double tip_d) { return shaftDiameterFor(tip_d); }
double penetrationFor(double tip_d, const TreeConfig& cfg) {
    if (cfg.penetration_table.empty()) return std::clamp(0.5 * tip_d, 0.08, 0.2);
    // Nearest measured diameter.
    const auto* best = &cfg.penetration_table.front();
    for (const auto& e : cfg.penetration_table)
        if (std::abs(e.first - tip_d) < std::abs(best->first - tip_d)) best = &e;
    return best->second;
}

// The lowest point of a head as appendPinhead draws it: the tip ball or the
// joint ball at the junction.
double headBottom(const Head& h) {
    const Vec3 d = normalized(h.dir);
    const double r_tip = h.spec.tip_diameter / 2, r_back = h.spec.shaft_diameter / 2;
    const Vec3 front = h.contact + d * (r_tip - h.spec.penetration);
    return std::min(front.z - r_tip, h.junction.z - r_back);
}

// A head that stands on the plate (Head::on_plate), along its own
// direction: the tip ball, kept above the plate, then the cone down to where
// its slanted end just meets the plate, and an upright foot under that end.
// Draws it into `m` when given; returns the foot's middle, on the plate.
struct PlateHeadShape {
    Vec3 d;            // its direction (unit)
    Vec3 front, end;   // the tip ball's centre; where the cone ends above its foot
    double r_tip = 0, r_end = 0;
};
PlateHeadShape plateHeadShape(const Head& h) {
    PlateHeadShape s;
    s.d = normalized(h.dir);  // heads point down, within the tilt limit
    const double down = std::max(-s.d.z, 1e-6), slant = std::sqrt(std::max(0.0, 1 - down * down));
    const double r_back = h.spec.shaft_diameter / 2;
    s.r_tip = h.spec.tip_diameter / 2;
    s.front = h.contact + s.d * (s.r_tip - h.spec.penetration);
    if (s.front.z < s.r_tip) s.front = s.front - s.d * ((s.r_tip - s.front.z) / down);  // deeper into the part, not the plate
    s.end = s.front;
    s.r_end = s.r_tip;
    const double end_z = r_back * slant;  // the slanted end's lowest edge on the plate
    if (s.front.z > end_z) {
        s.end = s.front + s.d * ((s.front.z - end_z) / down);
        s.r_end = r_back;
    }
    return s;
}
Vec3 plateHead(const Head& h, TriangleMesh* m, const GeometryQuality& q) {
    const PlateHeadShape s = plateHeadShape(h);
    if (m) appendSphere(*m, s.front, s.r_tip, q.segments(s.r_tip));
    if (m && s.r_end > s.r_tip) appendFrustum(*m, s.front, s.r_tip, s.end, s.r_end, q.segments(s.r_end));
    const Vec3 foot{s.end.x, s.end.y, 0};
    if (m && s.end.z > 1e-9) appendFrustum(*m, foot, s.r_end, s.end, s.r_end, q.segments(s.r_end));
    return foot;
}

// Two columns whose middles are closer than this (mm, under a 14 × 19 µm pixel) print as one shaft.
constexpr double kSameSpot = 0.01;

class Builder {
public:
    // `index`: an index of `m` made already (it must be of a mesh with the same faces as `m`), or none.
    Builder(const TriangleMesh& m, const TreeConfig& c, double min_raft, const AabbTree* index = nullptr)
        : mesh_(m), cfg_(c), tree_(index ? *index : own_.emplace(m)), first_layers_(std::max(min_raft, 0.5)) {
        out_.raft_top = cfg_.raft == RaftStyle::None ? 0.0 : std::max(cfg_.raft_thickness, min_raft);
    }

    SupportTree run(const std::vector<SupportPoint>& pts, const JobControl& ctl);

private:
    // Distance-based clearance along a segment (radius r around it).
    bool segmentClear(const Vec3& a, const Vec3& b, double r, double skip_start = 0) const {
        const double len = distance(a, b);
        const int n = std::max(2, static_cast<int>(std::ceil(len / 0.25)));
        for (int i = 0; i <= n; ++i) {
            const double t = static_cast<double>(i) / n;
            if (t * len < skip_start) continue;
            const Vec3 q = a + (b - a) * t;
            if (tree_.nearerThan(q, r + cfg_.clearance) || inDetail(q, r)) return false;
        }
        return true;
    }
    // A round of radius `r` at `q` reaches into a slot or hole, or the space
    // under its mouth, or within half the clearance of one (DetailMap).
    bool inDetail(const Vec3& q, double r, double gap_share = 1.0) const {
        return cfg_.details && !ignore_details_ &&
               cfg_.details->reaches(q, r + cfg_.clearance / 2 * gap_share, t_own_details);
    }
    // Set only while asking whether a dropped tip was kept out by a slot alone (run).
    bool ignore_details_ = false;
    // The slots the support being placed may go into: those its own tip sits
    // right over (its contact's centre inside the slot, seen from above). Something that starts in mid-air there
    // can only be held from inside the slot; a tip beside a slot keeps out of
    // it. And, last of all for a tip holding something that starts in mid-air
    // (an island) that found no way down at its place nor anywhere on its own
    // piece (run: t_beside_mouths), the space under a slot's opening right
    // beside it, as far as its own shaft and gap reach: the bar of short
    // segments on TheDipper_Front, a 1.2 mm slot along one side
    // (2026-11-18), had its tips moved across gaps onto the next wall and the
    // segments printed with nothing under them. The slot itself stays clear:
    // the head is checked from just below the contact down. Per thread, as
    // tips are worked out side by side.
    static thread_local const std::vector<int>* t_own_details;
    static thread_local bool t_beside_mouths;
    struct OwnDetails {
        std::vector<int> mine;
        const std::vector<int>* was;
        OwnDetails(const TreeConfig& c, const SupportPoint& p) : was(t_own_details) {
            if (c.details) {
                mine = c.details->under(p.pos, 0);
                if (t_beside_mouths && p.category == PointCategory::Island) {
                    const double r = shaftDiameterFor(p.tip_diameter) / 2 + c.clearance / 2;
                    for (const int i : c.details->under(p.pos, r, 0.1))
                        if (c.details->regions()[static_cast<std::size_t>(i)].mouth) mine.push_back(i);
                    std::sort(mine.begin(), mine.end());
                    mine.erase(std::unique(mine.begin(), mine.end()), mine.end());
                }
            }
            t_own_details = &mine;
        }
        ~OwnDetails() { t_own_details = was; }
        OwnDetails(const OwnDetails&) = delete;
        OwnDetails& operator=(const OwnDetails&) = delete;
    };
    // The gap a shaft of radius `r` straight down from `from` keeps to the
    // model at its nearest, down to where its foot starts; no more than
    // wanted_gap (it is not looked for further).
    double shaftRoom(const Vec3& from, double r) const {
        const double cap = r + cfg_.wanted_gap;
        const double bottom = out_.raft_top + cfg_.base_height;
        double room = cfg_.wanted_gap;
        for (double z = from.z; z >= bottom - 1e-9 && room > 1e-9; z -= 0.25)
            room = std::min(room, tree_.distanceBelow({from.x, from.y, z}, cap) - r);
        return std::max(0.0, room);
    }
    // A shaft of radius `r` straight down from `from` keeps its gap to the
    // model all the way to where its foot starts. Rays first (cheap, and they
    // see anything under the shaft down to the raft), then the distance along
    // the shaft itself: four rays miss a wall that passes between them.
    bool shaftClear(const Vec3& from, double r) const {
        const double bottom = out_.raft_top;
        if (from.z <= bottom) return true;
        if (tree_.anyHit(from, {0, 0, -1}, from.z - bottom)) return false;
        const double rr = r + cfg_.clearance;
        for (int k = 0; k < 4; ++k) {
            const double a = kPi / 2 * k + kPi / 4;
            const Vec3 o = from + Vec3{std::cos(a) * rr, std::sin(a) * rr, 0};
            if (tree_.anyHit(o, {0, 0, -1}, from.z - bottom)) return false;
        }
        const Vec3 foot_top{from.x, from.y, bottom + cfg_.base_height};
        return from.z <= foot_top.z || segmentClear(from, foot_top, r);
    }
    // The gap a pillar's foot keeps to the model.
    double footGap() const {
        return cfg_.raft == RaftStyle::None ? std::max(cfg_.clearance, cfg_.foot_clearance) : cfg_.clearance;
    }
    // The widest foot (its diameter where it stands) a pillar of shaft radius
    // `r` can have at `xy` and keep that gap: the tree's base_diameter where
    // there is room, less beside the model, under 2r where not even a straight
    // foot fits. The foot is a cone from that width up to the shaft's.
    double footRoom(const Vec2& xy, double r) const {
        const double z0 = out_.raft_top, h = cfg_.base_height, gap = footGap();
        double d = cfg_.base_diameter;
        for (double z = z0; z < z0 + h - 1e-9; z += 0.05) {
            const double t = (z - z0) / h;
            if (inDetail({xy.x, xy.y, z}, r * t)) return 0;  // in a slot, or a hole by the plate
            // (Where the model is further than would narrow the foot, the
            // nearest point need not be found: d stays as it is.)
            const double cap = d * (1 - t) / 2 + r * t + gap + 1e-6;
            const double dist = tree_.distanceBelow({xy.x, xy.y, z}, cap);
            if (dist >= cap) continue;
            const double room = dist - gap;  // the radius allowed at this height
            d = std::min(d, 2 * (room - r * t) / (1 - t));
        }
        return std::max(0.0, d);
    }
    // A pillar can stand under `from`: its shaft is clear and a foot fits.
    bool dropClear(const Vec3& from, double r) const {
        return shaftClear(from, r) && footRoom(from.xy(), r) >= 2 * r - 1e-9;
    }
    bool headClear(const Vec3& contact, const Vec3& dir, const PinheadSpec& s) const {
        // Rays along the cone surface, starting just outside the part: they
        // see walls and neighbouring features but not the surface the tip
        // sits on (which a distance test would always report as a hit).
        const Vec3 front = contact + dir * (s.tip_diameter / 2 - s.penetration);
        const Vec3 j = front + dir * (s.tip_diameter / 2 + s.head_length + s.shaft_diameter / 2);
        const Vec3 ref = std::abs(dir.z) < 0.9 ? Vec3{0, 0, 1} : Vec3{1, 0, 0};
        const Vec3 u = normalized(cross(ref, dir)), v = cross(dir, u);
        const Vec3 start = contact + dir * (s.tip_diameter / 2 + 0.05);
        const double r0 = s.tip_diameter / 2, r1 = s.shaft_diameter / 2 + cfg_.clearance;
        for (int k = -1; k < 8; ++k) {
            Vec3 off0{}, off1{};
            if (k >= 0) {
                const double a = 2 * kPi * k / 8;
                const Vec3 radial = u * std::cos(a) + v * std::sin(a);
                off0 = radial * r0;
                off1 = radial * r1;
            }
            const Vec3 a = start + off0, b = j + off1;
            const Vec3 d = b - a;
            if (tree_.anyHit(a, d, norm(d))) return false;
        }
        // Clear of the slots and holes beside it: from a little below the
        // contact (which may sit just inside a slot's edge) to the junction,
        // the cone and a share of the gap growing as it goes.
        if (cfg_.details)
            for (const double f : {0.4, 0.6, 0.8, 1.0}) {
                const Vec3 q = start + (j - start) * f;
                if (inDetail(q, r0 + (s.shaft_diameter / 2 - r0) * f, f)) return false;
            }
        return !tree_.nearerThan(j, s.shaft_diameter / 2 + cfg_.clearance);
    }
    // Room enough for a route: a route costs a longer support (a longer
    // lever under peel, more resin, a wider footprint), and a shaft twice the
    // least gap from the model is well clear of it, so routes go no further
    // than it takes to get that much (heads, which cost nothing to lean, aim
    // for wanted_gap).
    double routeRoom() const { return std::min(cfg_.wanted_gap, 2 * cfg_.clearance); }
    // Walk down at 45° from `from` in 16 directions to a clear vertical drop
    // to the raft (PrusaSlicer-style ground route search). Of the drops it
    // finds, the nearest with routeRoom() of room; with none, the one with
    // the most room (to the nearest 0.05 mm), then the nearest. In each
    // direction, past the first clear drop, a little further while that gains
    // room. With `better_than`, only a drop with more room than that counts.
    // `room` gets the drop's room.
    bool groundRoute(const Vec3& from, double r, double max_reach, Vec3& to, double* room = nullptr,
                     double better_than = -1) const {
        double best_room = -1, best_d = 1e9;
        const double enough = routeRoom();
        for (int k = 0; k < 16; ++k) {
            const double az = 2 * kPi * k / 16;
            const Vec3 step{std::cos(az), std::sin(az), -1.0};
            double first = -1;
            for (double d = 1.0; d <= max_reach; d += 1.0) {
                if (first >= 0 && d > first + 2.0 + 1e-9) break;
                if (best_room >= enough - 1e-9 && d >= best_d) break;  // no nearer one to find
                const Vec3 q = from + step * d;
                if (q.z < out_.raft_top + cfg_.base_height + 1.0) break;
                if (!segmentClear(from, q, r)) break;
                if (!dropClear(q, r)) continue;
                if (first < 0) first = d;
                const double g = std::min(enough, std::floor(shaftRoom(q, r) / 0.05 + 1e-9) * 0.05);
                if (g <= better_than + 1e-9) continue;
                if (g > best_room + 1e-9 || (g > best_room - 1e-9 && d < best_d)) {
                    best_room = g;
                    best_d = d;
                    to = q;
                }
            }
        }
        if (room) *room = best_room;
        return best_room >= 0;
    }
    // Where a pillar can stand on the model below `from`: straight down, else
    // the nearest spot a 45° walk reaches (as for the raft). Its shaft keeps
    // the gap to the model all the way down, and the face it lands on is no
    // steeper than max_anchor_slope_deg, so the foot sits on it. `top` is the
    // pillar's top; `foot` and `foot_n` are where it meets the model.
    //
    // A foot goes outside every no-tip zone that keeps supports off the model (TreeConfig::zones); only where no
    // other spot will do does it stand in one (`in_zone` then set).
    bool modelStand(const Vec3& from, double r, Vec3& top, Vec3& foot, Vec3& foot_n, bool* in_zone = nullptr) const {
        if (in_zone) *in_zone = false;
        if (modelStandIn(from, r, top, foot, foot_n, false)) return true;
        if (!feetZones() || !modelStandIn(from, r, top, foot, foot_n, true)) return false;
        if (in_zone) *in_zone = true;
        return true;
    }
    // Whether any no-tip zone keeps supports off the model.
    bool feetZones() const {
        if (!cfg_.zones) return false;
        for (const auto& z : *cfg_.zones)
            if (z.supports_too) return true;
        return false;
    }
    // Whether a foot at `p`, on a face facing `n`, is inside a zone that keeps supports off the model.
    bool footInZone(const Vec3& p, const Vec3& n) const {
        if (!cfg_.zones) return false;
        for (const auto& z : *cfg_.zones)
            if (z.supports_too && inZone(z, p, n)) return true;
        return false;
    }
    // Whether a tip's contact at `p`, on a face facing `n`, is inside any no-tip zone.
    bool tipInZone(const Vec3& p, const Vec3& n) const {
        if (!cfg_.zones) return false;
        for (const auto& z : *cfg_.zones)
            if (inZone(z, p, n)) return true;
        return false;
    }
    bool modelStandIn(const Vec3& from, double r, Vec3& top, Vec3& foot, Vec3& foot_n, bool allow_zone) const {
        if (cfg_.max_model_anchor_drop <= 0) return false;
        const double min_up = std::cos(deg2rad(cfg_.max_anchor_slope_deg));
        auto stands = [&](const Vec3& q) {
            const auto hit = tree_.raycast(q, {0, 0, -1}, 1e9);
            if (!hit) return false;
            // Room for a foot under the shaft; and the limit is on how far below
            // the head the model is, so a walk down can't get around it.
            if (q.z - hit->point.z <= 1.0 || from.z - hit->point.z > cfg_.max_model_anchor_drop) return false;
            const Vec3 n = mesh_.faceNormal(hit->face);
            if (n.z < min_up) return false;
            if (!allow_zone && footInZone(hit->point, n)) return false;
            // The shaft ends a head's length above the model; below that its
            // foot narrows to the contact.
            const Vec3 shaft_end{q.x, q.y, hit->point.z + 1.0 + r};
            if (shaft_end.z < q.z && !segmentClear(q, shaft_end, r)) return false;
            top = q;
            foot = hit->point;
            foot_n = n;
            return true;
        };
        if (stands(from)) return true;
        double best = 1e9;
        Vec3 bt, bf, bn;
        for (int k = 0; k < 16; ++k) {
            const double az = 2 * kPi * k / 16;
            const Vec3 step{std::cos(az), std::sin(az), -1.0};
            for (double d = 1.0; d <= cfg_.max_route_length && d < best; d += 1.0) {
                const Vec3 q = from + step * d;
                if (!segmentClear(from, q, r)) break;
                if (stands(q)) {
                    best = d;
                    bt = top;
                    bf = foot;
                    bn = foot_n;
                    break;
                }
            }
        }
        if (best == 1e9) return false;
        top = bt;
        foot = bf;
        foot_n = bn;
        return true;
    }
    void warn(const std::string& code, const std::string& msg, const Vec3& where) {
        out_.warnings.push_back({code, msg, -1, where});
    }

    // The directions a head may take at a face with outward normal `n`:
    // `first`, then a fan sorted by closeness to it.
    std::vector<Vec3> headDirections(const Vec3& first) const {
        std::vector<Vec3> cands{first};
        for (double tilt : {0.0, 10.0, 20.0, 30.0, 40.0, cfg_.max_head_tilt_deg})
            for (int k = 0; k < 16; ++k) {
                const double az = 2 * kPi * k / 16, t = deg2rad(tilt);
                cands.push_back({std::sin(t) * std::cos(az), std::sin(t) * std::sin(az), -std::cos(t)});
            }
        std::stable_sort(cands.begin() + 1, cands.end(),
                         [&](const Vec3& a, const Vec3& b) { return dot(a, first) > dot(b, first); });
        return cands;
    }
    static Vec3 junctionOf(const Vec3& contact, const Vec3& d, const PinheadSpec& s) {
        const Vec3 front = contact + d * (s.tip_diameter / 2 - s.penetration);
        return front + d * (s.tip_diameter / 2 + s.head_length + s.shaft_diameter / 2);
    }
    // How far to the side the model is from a head that stands on the plate,
    // within the first layers' height, beyond the head's own surface. Sideways
    // only (what is above it is the face it holds), and not the last stretch
    // below its tip, which runs beside that face.
    double plateHeadGap(const Head& h) const {
        const PlateHeadShape s = plateHeadShape(h);
        const double reach = std::max(s.r_end, s.r_tip) + footGap() + 0.05;
        double gap = 1e9;
        auto look = [&](const Vec3& q, double r) {
            for (int k = 0; k < 16; ++k) {
                const double a = 2 * kPi * k / 16;
                const auto hit = tree_.raycast(q, {std::cos(a), std::sin(a), 0}, reach);
                if (hit) gap = std::min(gap, distance(q, hit->point) - r);
            }
        };
        for (double z = 0.02; z <= std::min(s.end.z, first_layers_); z += 0.05) look({s.end.x, s.end.y, z}, s.r_end);
        const double len = distance(s.front, s.end);
        for (double t = len; t >= 0.25; t -= 0.05) {
            const Vec3 q = s.front + s.d * t;
            if (q.z > first_layers_) break;
            look(q, s.r_tip + (s.r_end - s.r_tip) * (len > 0 ? t / len : 1.0));
        }
        return gap;
    }
    void settlePlateHead(const SupportPoint& p, Head& h);

    bool placeHead(const SupportPoint& p, Head& h, bool& drop_ok) const;
    // Whether the model runs unbroken just behind the face from contact `a` to contact `b` (outward normal `n`).
    bool samePiece(const Vec3& a, const Vec3& b, const Vec3& n) const;
    bool placeStub(const SupportPoint& p, int point);
    // A head for `p` at its own size and what it stands on (a pillar, a
    // bridge to one, a route to the raft, or the model below). False, with
    // nothing kept, when there is none; `why` is the warning's code then.
    // What supporting a tip where it was planned asks of the model alone:
    // its head, the room for a foot under it, a route down and a spot to
    // stand on the model. Nothing built so far takes part, so this is worked
    // out for every tip side by side before they are joined in order; each
    // part only as far as supportTip would get to it.
    struct Ahead {
        bool head = false, drop_ok = false, plate = false;
        Head h;
        double room = 0;                  // footRoom under the junction (with drop_ok)
        bool route = false;               // groundRoute found a way...
        Vec3 route_end;
        double route_room = 0;            // ...and the room for a foot where it lands
        bool stand = false;               // modelStand found a spot
        bool stand_in_zone = false;       // ...inside a no-tip zone, no other being in reach
        Vec3 stand_top, foot, foot_n;
        // A straight drop with less than wanted_gap of room: a short route
        // to a drop with more (roomierDrop), and the room for a foot there.
        bool roomier = false;
        Vec3 roomier_end;
        double roomier_foot = 0;
        // A way down that needs none of the supports made before it: given
        // this, supportTip finds one whatever was made before.
        bool sure = false;
    };
    // How far a shaft that would run close beside the model walks at 45° for
    // more room (mm).
    static constexpr double kRoomReach = 3.0;
    // A route from `from` to a drop with more room than the straight one
    // (by 0.1 mm at least), within kRoomReach.
    bool roomierDrop(const Vec3& from, double r, Vec3& to, double& foot) const {
        const double straight = shaftRoom(from, r);
        const double enough = routeRoom();
        if (straight >= enough - 1e-9) return false;
        double got = 0;
        if (!groundRoute(from, r, kRoomReach, to, &got, std::min(straight + 0.1, enough) - 1e-9)) return false;
        foot = footRoom(to.xy(), r);
        return foot >= 2 * r - 1e-9;
    }
    // A pillar where a route from head `hi`'s junction lands: a diagonal
    // bridge to its top.
    void routedPillar(int hi, const Vec3& end, double foot_room);
    // `to_the_end`: also as far as supportTip goes on with nothing worked out
    // ahead (a stand on the model under a straight drop whose foot would be in
    // a slot), so that supportTip given it does what it does given none.
    Ahead workOut(const SupportPoint& p, bool to_the_end = false) const;
    // What supportSmallerOrMoved tries for a tip, in order: smaller where it
    // is, then nearby on the same face. And as many of them as were worked out
    // ahead (workOut, to the end), from the first.
    struct Try {
        SupportPoint q;
        double moved = 0;
    };
    struct Tries {
        std::vector<Try> list;
        std::vector<Ahead> ahead;
    };
    std::vector<Try> triesFor(const SupportPoint& p) const;
    // `ahead`: that tip's work, done before (null: done here).
    bool supportTip(const SupportPoint& p, int pi, const char*& why, const Ahead* ahead = nullptr);
    // The same at the planned size, then smaller ones; then a little way
    // across the same face. True when one of them got a head.
    bool supportSmallerOrMoved(const SupportPoint& p, int pi, Tries* known = nullptr);
    bool attachToPillar(int head);
    // `head`'s junction lies in the junction of a head that has a way down to
    // the raft (the two are one ball in the print): it shares that junction
    // and that way down. False when there is no such head.
    bool shareJunction(int head);
    // A support that stands on the model within kSameFootSpot of `foot`, or -1.
    int standsOnSpot(const Vec3& foot) const;
    // `head` joins pillar `pillar`, which stands on the model where its own
    // pillar (from `stand` down) would have stood. False when it can't.
    bool joinOnModel(int head, int pillar, const Vec3& stand);
    // `top`: where the pillar starts when that isn't the head's junction (a
    // bridge leads there).
    void newPillar(int head, bool on_model, const Vec3& anchor = {}, const Vec3& anchor_n = {},
                   const Vec3* top = nullptr);
    void brace();
    void braceGroup(bool on_model);
    void raft();
    // A pillar standing in a longer column (the two one shaft in the print) is drawn as that column.
    void foldColumns();
    void mergePillars();
    // A column that drops further than fold_min_drop to its foot (TreeConfig::fold_min_drop).
    bool tall(const Pillar& P) const {
        return !P.on_model && P.top - (out_.raft_top + cfg_.base_height) > cfg_.fold_min_drop;
    }
    // Two tall columns closer than this are one: no brace or branch between them.
    double apart(const Pillar& A, const Pillar& B) const { return tall(A) && tall(B) ? kSameSpot : 1e-6; }

    const TriangleMesh& mesh_;
    const TreeConfig& cfg_;
    std::optional<AabbTree> own_;  // the index when none was given (before `tree_`: made first)
    const AabbTree& tree_;
    // How high the long-exposure layers reach (and a little above): what
    // stands on the plate there cures wider than drawn.
    double first_layers_ = 0.5;
    SupportTree out_;
};

bool Builder::placeHead(const SupportPoint& p, Head& h, bool& drop_ok) const {
    PinheadSpec s;
    s.tip_diameter = p.tip_diameter;
    s.penetration = penetrationFor(p.tip_diameter, cfg_);
    s.head_length = cfg_.head_length;
    s.shaft_diameter = shaftFor(p.tip_diameter);
    const Vec3 n = normalized(p.normal);
    const Vec3 preferred = headDirection(n, cfg_.max_head_tilt_deg);

    // Candidate directions: the preferred one first, then a fan sorted by
    // closeness to it. A head must leave the surface (dir · n > cos 80°).
    // Of the heads with a clear drop, the first whose shaft has wanted_gap of
    // room; else the one with the most room (to the nearest 0.05 mm), the
    // earliest of those.
    const std::vector<Vec3> cands = headDirections(preferred);
    const double min_dot = std::cos(deg2rad(80.0));
    int fallback = -1;
    double best_room = -1;
    Head best;
    for (size_t i = 0; i < cands.size(); ++i) {
        const Vec3& d = cands[i];
        if (dot(d, n) < min_dot) continue;
        for (double len : {cfg_.head_length, cfg_.head_length * 0.6}) {
            PinheadSpec si = s;
            si.head_length = len;
            if (!headClear(p.pos, d, si)) continue;
            const Vec3 j = junctionOf(p.pos, d, si);
            if (shaftClear(j, si.shaft_diameter / 2)) {
                const double room = std::floor(shaftRoom(j, si.shaft_diameter / 2) / 0.05 + 1e-9) * 0.05;
                if (room > best_room + 1e-9) {
                    best_room = room;
                    best = Head{-1, p.pos, d, j, si};
                }
                if (room >= cfg_.wanted_gap - 1e-9) break;
                continue;
            }
            if (fallback < 0) {
                fallback = static_cast<int>(i);
                h = Head{-1, p.pos, d, j, si};
            }
        }
        if (best_room >= cfg_.wanted_gap - 1e-9) break;
    }
    if (best_room >= 0) {
        h = best;
        drop_ok = true;
        return true;
    }
    drop_ok = false;
    return fallback >= 0;
}

// A head that stands on the plate itself: like a pillar's foot, it keeps the
// wider gap to the model beside it down where the first layers cure wide. It
// leans away from a wall if another direction has the room, else its base
// narrows, down to the tip's own width; with no room even then it is reported.
void Builder::settlePlateHead(const SupportPoint& p, Head& h) {
    const double need = footGap() - 1e-9;
    double best_gap = plateHeadGap(h);
    if (best_gap >= need) return;
    const Vec3 n = normalized(p.normal);
    const double min_dot = std::cos(deg2rad(80.0));
    Head best = h;
    for (const Vec3& d : headDirections(normalized(h.dir))) {
        if (dot(d, n) < min_dot || !headClear(p.pos, d, h.spec)) continue;
        Head c = h;
        c.dir = d;
        c.junction = junctionOf(p.pos, d, c.spec);
        if (headBottom(c) >= 0) continue;  // would no longer reach the plate itself
        const double g = plateHeadGap(c);
        if (g >= need) {
            h = c;
            return;
        }
        if (g > best_gap) {
            best = c;
            best_gap = g;
        }
    }
    h = best;
    const double tip = h.spec.tip_diameter;
    for (double d = h.spec.shaft_diameter - 0.2; d > tip + 1e-9; d -= 0.2) {
        Head c = h;
        c.spec.shaft_diameter = d;
        if (plateHeadGap(c) >= need) {
            h = c;
            return;
        }
    }
    h.spec.shaft_diameter = tip;  // a straight column
    const double g = plateHeadGap(h);
    if (g < need) {
        std::ostringstream m;
        m << "a tip just above the plate stands " << std::max(0.0, g) << " mm from the model beside it; the first "
          << "layers cure wider than drawn, so it may stick to the model there";
        warn("foot_near_model", m.str(), {h.contact.x, h.contact.y, 0});
    }
}

// No head fits at `p`: when the model is just below, a straight column as wide
// as the tip, sunk into both, holds it from there.
bool Builder::placeStub(const SupportPoint& p, int point) {
    if (cfg_.max_stub_length <= 0) return false;
    const double d = p.tip_diameter, r = d / 2, pen = penetrationFor(d, cfg_);
    const Vec3 start = p.pos - Vec3{0, 0, 0.02};  // just clear of the face the tip touches
    const auto hit = tree_.raycast(start, {0, 0, -1}, cfg_.max_stub_length);
    if (!hit) return false;
    const double gap = p.pos.z - hit->point.z;
    if (gap < 0.05) return false;                          // touching: it prints joined on
    if (mesh_.faceNormal(hit->face).z < 0.2) return false;  // a wall, not a face to stand on
    // Nothing beside the column on its way down.
    for (double t : {0.25, 0.5, 0.75}) {
        const Vec3 q{p.pos.x, p.pos.y, p.pos.z - gap * t};
        for (int k = 0; k < 8; ++k) {
            const double a = 2 * kPi * k / 8;
            if (tree_.anyHit(q, {std::cos(a), std::sin(a), 0}, r + 0.05)) return false;
        }
    }
    Head h;
    h.point = point;
    h.contact = p.pos;
    h.dir = {0, 0, -1};
    h.junction = hit->point;
    h.spec.tip_diameter = d;
    h.spec.penetration = pen;
    h.spec.shaft_diameter = d;
    h.spec.head_length = gap;
    h.stub = true;
    out_.heads.push_back(h);
    out_.stubs.push_back({p.pos + Vec3{0, 0, pen}, hit->point - Vec3{0, 0, pen}, d});
    std::ostringstream m;
    m << "no room for a support head: a " << gap << " mm column from the model just below holds the tip; leaves a "
      << "small mark there";
    warn("anchor_on_model", m.str(), hit->point);
    if (footInZone(hit->point, mesh_.faceNormal(hit->face)))
        warn("support_in_zone",
             "a support stands on the model inside a no-tip zone: a short column from the tip is all that holds it",
             hit->point);
    return true;
}

// Two junctions closer than this (mm) are one ball in the print: a head whose
// junction is that near another's stands in the same place.
constexpr double kSameJunction = 0.25;

bool Builder::shareJunction(int hi) {
    const Head& h = out_.heads[hi];
    int with = -1, on = -1;
    double nearest = kSameJunction;
    for (size_t pi = 0; pi < out_.pillars.size(); ++pi) {
        const Pillar& P = out_.pillars[pi];
        if (P.on_model || P.tips >= cfg_.max_tips_per_trunk) continue;
        for (int g : P.heads) {
            const double d = distance(out_.heads[static_cast<size_t>(g)].junction, h.junction);
            if (g != hi && d < nearest) {
                nearest = d;
                with = g;
                on = static_cast<int>(pi);
            }
        }
    }
    if (with < 0) return false;
    // (That head's way down is known to be clear; this one adds nothing to it but the step across.)
    const Vec3 to = out_.heads[static_cast<size_t>(with)].junction;
    if (nearest > 1e-9) out_.bridges.push_back({h.junction, to, h.spec.shaft_diameter});
    Pillar& P = out_.pillars[static_cast<size_t>(on)];
    P.heads.push_back(hi);
    ++P.tips;
    return true;
}

bool Builder::attachToPillar(int hi) {
    Head& h = out_.heads[hi];
    struct Candidate {
        double d;
        int pillar;
        Vec3 attach;
    };
    std::vector<Candidate> found;
    for (size_t pi = 0; pi < out_.pillars.size(); ++pi) {
        const Pillar& P = out_.pillars[pi];
        if (P.on_model || P.bridges >= cfg_.max_heads_per_pillar - 1) continue;
        const double d = distance(P.xy, h.junction.xy());
        if (d > cfg_.max_bridge_length) continue;
        // 45° descent from the junction to the pillar axis.
        const Vec3 attach{P.xy.x, P.xy.y, h.junction.z - d};
        if (attach.z < out_.raft_top + cfg_.base_height + 1.0) continue;
        found.push_back({d, static_cast<int>(pi), attach});
    }
    // Nearest first (ties by pillar), where the bridge to it is clear of the
    // model (asked in that order, so only as far as the one taken). The pillar
    // grows by 0.1 mm for each tip it takes on, so all of it, raised to the
    // new top, must keep its gap to the model at the new width, and its foot
    // must still fit: a pillar that was placed right at its gap beside a wall
    // would otherwise grow into it.
    std::stable_sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) { return a.d < b.d; });
    for (const Candidate& c : found) {
        if (!segmentClear(h.junction, c.attach, h.spec.shaft_diameter / 2)) continue;
        Pillar& P = out_.pillars[c.pillar];
        const double grown = std::max(P.diameter, h.spec.shaft_diameter) + 0.1;
        const double top = std::max(P.top, c.attach.z);
        if (!segmentClear({P.xy.x, P.xy.y, P.bottom}, {P.xy.x, P.xy.y, top}, grown / 2)) continue;
        const double foot = P.base_diameter > 0 ? P.base_diameter : cfg_.base_diameter;
        const double room = footRoom(P.xy, grown / 2);
        if (room < grown - 1e-9) continue;
        out_.bridges.push_back({h.junction, c.attach, h.spec.shaft_diameter});
        P.top = top;
        P.lowest_attach = std::min(P.lowest_attach, c.attach.z);
        P.heads.push_back(hi);
        ++P.bridges;
        ++P.tips;
        P.diameter = grown;
        P.base_diameter = std::max(grown, std::min(foot, room));
        return true;
    }
    return false;
}

// Two supports that stand on the model closer than this (mm, foot to foot)
// are one in the print: their feet, 0.4 mm contacts that widen to the shaft
// within 1 mm, fuse just above the surface, and what both hold comes down on
// one spot. (At 1 mm apart each was found to carry its own tip's load.)
constexpr double kSameFootSpot = 0.75;

int Builder::standsOnSpot(const Vec3& foot) const {
    int best = -1;
    double best_d = kSameFootSpot;
    for (size_t pi = 0; pi < out_.pillars.size(); ++pi) {
        const Pillar& P = out_.pillars[pi];
        if (!P.on_model) continue;
        const double d = distance(P.anchor_contact, foot);
        if (d < best_d) {
            best_d = d;
            best = static_cast<int>(pi);
        }
    }
    return best;
}

bool Builder::joinOnModel(int hi, int pi, const Vec3& stand) {
    const Head& h = out_.heads[hi];
    Pillar& P = out_.pillars[pi];
    if (P.tips >= cfg_.max_tips_per_trunk) return false;
    const double r = h.spec.shaft_diameter / 2;
    const double d = distance(stand.xy(), P.xy);
    // Down at 45° onto its shaft. A support too short to have one is head and
    // foot only: then across, to where its shaft would start.
    const Vec3 at{P.xy.x, P.xy.y, std::max(stand.z - d, std::min(stand.z, P.bottom))};
    if (d > 1e-9 && !segmentClear(stand, at, r)) return false;
    const Vec3 shaft_top{P.xy.x, P.xy.y, std::max(P.top, P.bottom)};
    if (at.z > shaft_top.z && !segmentClear(shaft_top, at, P.diameter / 2)) return false;
    if (distance(stand, h.junction) > 1e-9) out_.bridges.push_back({h.junction, stand, h.spec.shaft_diameter});
    if (distance(stand, at) > 1e-9) out_.bridges.push_back({stand, at, h.spec.shaft_diameter});
    P.top = std::max(P.top, at.z);
    P.lowest_attach = std::min(P.lowest_attach, at.z);
    P.heads.push_back(hi);
    ++P.bridges;
    ++P.tips;
    // The foot is pulled as hard as its tips are together: as much contact as they have.
    const double mine = std::max(0.4, h.spec.tip_diameter);
    P.foot_tip = std::sqrt(P.foot_tip * P.foot_tip + mine * mine);
    return true;
}

void Builder::routedPillar(int hi, const Vec3& end, double foot_room) {
    const Head& h = out_.heads[static_cast<size_t>(hi)];
    out_.bridges.push_back({h.junction, end, h.spec.shaft_diameter});
    Pillar P;
    P.xy = end.xy();
    P.top = end.z;
    P.bottom = out_.raft_top + cfg_.base_height;
    P.diameter = h.spec.shaft_diameter;
    P.base_diameter = std::min(cfg_.base_diameter, foot_room);
    P.heads.push_back(hi);
    P.bridges = 1;
    // The bridge lands on its top: a later head may raise the top, and a
    // merge into a trunk must still start below where this bridge lands.
    P.lowest_attach = end.z;
    out_.pillars.push_back(P);
}

void Builder::newPillar(int hi, bool on_model, const Vec3& anchor, const Vec3& anchor_n, const Vec3* top) {
    const Head& h = out_.heads[hi];
    const Vec3 t = top ? *top : h.junction;
    Pillar P;
    P.xy = t.xy();
    P.top = t.z;
    P.diameter = h.spec.shaft_diameter;
    P.heads.push_back(hi);
    P.on_model = on_model;
    if (on_model) {
        P.anchor_contact = anchor;
        P.anchor_normal = anchor_n;
        P.bottom = anchor.z + 1.0 + P.diameter / 2;  // a reversed pinhead below
        // The foot is pulled as hard as the tip is: as wide a contact, sunk as deep.
        P.foot_tip = std::max(0.4, h.spec.tip_diameter);
    } else {
        P.bottom = out_.raft_top + cfg_.base_height;
    }
    out_.pillars.push_back(P);
}

void Builder::brace() {
    braceGroup(false);  // the pillars on the raft, with each other
    braceGroup(true);   // those standing on the model, with each other
}

void Builder::braceGroup(bool on_model) {
    // Minimum spanning tree over the group's pillars (Prim, O(n²)).
    std::vector<int> idx;
    for (size_t i = 0; i < out_.pillars.size(); ++i)
        if (out_.pillars[i].on_model == on_model && !out_.pillars[i].merged) idx.push_back(static_cast<int>(i));
    // What a pillar stands on, and where its shaft starts above that.
    auto ground = [&](const Pillar& P) { return P.on_model ? P.anchor_contact.z : out_.raft_top; };
    auto shaftFoot = [&](const Pillar& P) { return P.on_model ? P.bottom : out_.raft_top + cfg_.base_height; };
    const size_t n = idx.size();
    if (n < 2) return;
    std::vector<double> best(n, 1e300);
    std::vector<int> parent(n, -1);
    std::vector<char> in(n, 0);
    best[0] = 0;
    for (size_t it = 0; it < n; ++it) {
        int u = -1;
        for (size_t i = 0; i < n; ++i)
            if (!in[i] && (u < 0 || best[i] < best[u])) u = static_cast<int>(i);
        in[u] = 1;
        for (size_t v = 0; v < n; ++v) {
            if (in[v]) continue;
            const double d = distance(out_.pillars[idx[u]].xy, out_.pillars[idx[v]].xy);
            if (d < best[v]) { best[v] = d; parent[v] = u; }
        }
    }
    for (size_t v = 1; v < n; ++v) {
        if (parent[v] < 0 || best[v] > cfg_.brace_max_distance) continue;
        const Pillar& A = out_.pillars[idx[parent[v]]];
        const Pillar& B = out_.pillars[idx[v]];
        if (best[v] < apart(A, B)) continue;
        const double h = std::min(A.top, B.top) - cfg_.flex_zone;
        const double z0 = std::max(shaftFoot(A), shaftFoot(B)) + 1.0;
        if (std::max(A.top - ground(A), B.top - ground(B)) < cfg_.brace_min_height || h - z0 < best[v]) continue;
        // No-trap rule: pillars, brace and what they stand on form a closed
        // loop. If any model material passes between the two pillars below the
        // braces, that loop would encircle it and the supports could not come off.
        bool fenced = false;
        for (double z = std::max(ground(A), ground(B)) + 0.25; z <= h && !fenced; z += 0.25) {
            const Vec3 a{A.xy.x, A.xy.y, z}, b{B.xy.x, B.xy.y, z};
            if (tree_.anyHit(a, b - a, distance(a, b))) fenced = true;
        }
        if (fenced) {
            ++out_.braces_skipped_trap;
            continue;
        }
        // Zig-zag at 45°, levels at least `brace_step` apart; none ends just below where a folded pillar joins
        // its column (in the flex zone of that pillar's heads).
        const auto nearJoint = [&](const Pillar& P, double z) {
            return std::any_of(P.joints.begin(), P.joints.end(),
                               [&](double j) { return z > j - cfg_.flex_zone && z <= j; });
        };
        bool from_a = true;
        for (double z = z0; z + best[v] <= h; z += std::max(best[v], cfg_.brace_step)) {
            const Pillar& lo = from_a ? A : B;
            const Pillar& hi = from_a ? B : A;
            const Vec3 a{lo.xy.x, lo.xy.y, z};
            const Vec3 b{hi.xy.x, hi.xy.y, z + best[v]};
            if (!nearJoint(lo, z) && !nearJoint(hi, z + best[v]) && segmentClear(a, b, cfg_.brace_diameter / 2))
                out_.braces.push_back({a, b, cfg_.brace_diameter});
            from_a = !from_a;
        }
    }
}

void Builder::foldColumns() {
    // Tallest first: each pillar is drawn as the nearest longer column within kSameSpot that has room for its tips,
    // else stays a column of its own. What the heads chose (their pillars, bridges and routes) is as it was.
    const size_t n = out_.pillars.size();
    std::vector<size_t> order(n);
    std::iota(order.begin(), order.end(), size_t{0});
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return out_.pillars[a].top > out_.pillars[b].top; });
    std::vector<size_t> columns;
    std::vector<char> gone(n, 0);
    for (const size_t q : order) {
        const Pillar& Q = out_.pillars[q];
        if (Q.on_model) continue;
        size_t into = n;
        double nearest = kSameSpot;
        for (const size_t c : columns) {
            const Pillar& P = out_.pillars[c];
            if (!tall(P) || P.tips + Q.tips > cfg_.max_tips_per_trunk) continue;
            if (const double d = distance(P.xy, Q.xy); d < nearest) {
                nearest = d;
                into = c;
            }
        }
        if (into == n) {
            columns.push_back(q);
            continue;
        }
        Pillar& P = out_.pillars[into];
        if (Q.diameter > P.diameter) {
            // As wide as the wider of the two all the way down: where that has no room, both stay.
            const double room = footRoom(P.xy, Q.diameter / 2);
            if (!segmentClear({P.xy.x, P.xy.y, P.bottom}, {P.xy.x, P.xy.y, P.top}, Q.diameter / 2) ||
                room < Q.diameter - 1e-9) {
                columns.push_back(q);
                continue;
            }
            P.diameter = Q.diameter;
            P.base_diameter = std::max(P.diameter, std::min(P.base_diameter > 0 ? P.base_diameter : cfg_.base_diameter,
                                                            room));
        }
        P.heads.insert(P.heads.end(), Q.heads.begin(), Q.heads.end());
        P.tips += Q.tips;
        P.bridges += Q.bridges;
        P.lowest_attach = std::min(P.lowest_attach, Q.lowest_attach);
        P.joints.push_back(Q.top);
        P.joints.insert(P.joints.end(), Q.joints.begin(), Q.joints.end());
        gone[q] = 1;
        ++out_.folded;
    }
    if (out_.folded == 0) return;
    std::vector<Pillar> kept;
    kept.reserve(n - out_.folded);
    for (size_t i = 0; i < n; ++i)
        if (!gone[i]) kept.push_back(std::move(out_.pillars[i]));
    out_.pillars = std::move(kept);
}

void Builder::mergePillars() {
    if (!cfg_.merge_pillars) return;
    const double z_floor = out_.raft_top + cfg_.base_height + 1.0;
    auto active = [&](const Pillar& P) { return !P.on_model && !P.merged; };
    // Closest mergeable pair first (deterministic: ties by index), one pair at a time. Whether two pillars can
    // merge is theirs and the model's alone (their places, tops, widths and tips; the room beside the model): a
    // merge elsewhere changes neither. So the pairs in reach wait in order of distance, each is checked once, and
    // the first that can merge does; one that can't is not asked again. The next few not yet asked are asked side
    // by side (the checks are most of the work), and what each answered is kept until its turn.
    struct Pair {
        double d;
        int i, j;     // i < j
        int ok = -1;  // whether they can merge; -1: not asked yet
    };
    const auto after = [](const Pair& a, const Pair& b) {
        if (a.d != b.d) return a.d > b.d;
        return a.i != b.i ? a.i > b.i : a.j > b.j;
    };
    std::priority_queue<Pair, std::vector<Pair>, decltype(after)> waiting(after);
    const auto inReach = [&](int i, int j) {
        const Pillar& A = out_.pillars[static_cast<size_t>(i)];
        const Pillar& B = out_.pillars[static_cast<size_t>(j)];
        if (!active(A) || !active(B)) return;
        const double d = distance(A.xy, B.xy);
        if (d > cfg_.max_merge_distance || d < apart(A, B)) return;
        if (A.tips + B.tips > cfg_.max_tips_per_trunk) return;
        waiting.push({d, i, j});
    };
    // Where a pair's branches start (below the flex zone of the lower pillar, and below every bridge already
    // attached to either shaft) and meet at 45°.
    struct Meet {
        double zs;
        Vec3 m;
    };
    const auto meetOf = [&](const Pair& p) {
        const Pillar& A = out_.pillars[static_cast<size_t>(p.i)];
        const Pillar& B = out_.pillars[static_cast<size_t>(p.j)];
        double zs = std::min({std::min(A.top, B.top) - cfg_.flex_zone, A.lowest_attach - 0.5,
                              B.lowest_attach - 0.5});
        for (const Pillar* P : {&A, &B})  // below every place a folded pillar joins either, as below its top
            for (double j : P->joints) zs = std::min(zs, j - cfg_.flex_zone);
        const Vec2 mid = (A.xy + B.xy) * 0.5;
        return Meet{zs, {mid.x, mid.y, zs - p.d / 2}};
    };
    const auto canMerge = [&](const Pair& p) {
        const Pillar& A = out_.pillars[static_cast<size_t>(p.i)];
        const Pillar& B = out_.pillars[static_cast<size_t>(p.j)];
        const auto [zs, m] = meetOf(p);
        if (m.z < z_floor) return false;
        const double r_new = std::min(cfg_.max_trunk_diameter, std::hypot(A.diameter, B.diameter)) / 2;
        if (!segmentClear({A.xy.x, A.xy.y, zs}, m, A.diameter / 2)) return false;
        if (!segmentClear({B.xy.x, B.xy.y, zs}, m, B.diameter / 2)) return false;
        if (!dropClear(m, r_new)) return false;
        // ...and keeps the room its two pillars had (up to wanted_gap).
        const double had = std::min({cfg_.wanted_gap, shaftRoom({A.xy.x, A.xy.y, zs}, A.diameter / 2),
                                     shaftRoom({B.xy.x, B.xy.y, zs}, B.diameter / 2)});
        return shaftRoom(m, r_new) >= had - 0.05;
    };
    for (size_t i = 0; i < out_.pillars.size(); ++i)
        for (size_t j = i + 1; j < out_.pillars.size(); ++j) inReach(static_cast<int>(i), static_cast<int>(j));
    const size_t ask_at_once = 4 * static_cast<size_t>(resolveThreads(0));
    std::vector<Pair> next;
    std::vector<size_t> ask;
    while (!waiting.empty()) {
        // The pairs next in turn, both still standing: up to the first known to merge, or as many not yet asked as
        // are asked at once.
        next.clear();
        ask.clear();
        while (!waiting.empty() && ask.size() < ask_at_once) {
            const Pair p = waiting.top();
            waiting.pop();
            if (!active(out_.pillars[static_cast<size_t>(p.i)]) || !active(out_.pillars[static_cast<size_t>(p.j)]))
                continue;  // merged since
            if (p.ok < 0) ask.push_back(next.size());
            next.push_back(p);
            if (p.ok > 0) break;
        }
        parallelFor(ask.size(), 0, [&](size_t k) {
            Pair& p = next[ask[k]];
            p.ok = canMerge(p) ? 1 : 0;
        });
        // The first that can merges; those after it wait their turn again, with their answers.
        size_t k = 0;
        while (k < next.size() && next[k].ok == 0) ++k;
        if (k == next.size()) continue;
        for (size_t q = k + 1; q < next.size(); ++q)
            if (next[q].ok > 0) waiting.push(next[q]);
        const Pair& p = next[k];
        const auto [zs, m] = meetOf(p);
        const Pillar& A = out_.pillars[static_cast<size_t>(p.i)];
        const Pillar& B = out_.pillars[static_cast<size_t>(p.j)];
        Pillar C;
        C.xy = m.xy();
        C.top = m.z;
        C.bottom = out_.raft_top + cfg_.base_height;
        C.diameter = std::min(cfg_.max_trunk_diameter, std::hypot(A.diameter, B.diameter));
        C.base_diameter = std::max(C.diameter, std::min(cfg_.base_diameter, footRoom(C.xy, C.diameter / 2)));
        C.tips = A.tips + B.tips;
        out_.branches.push_back({{A.xy.x, A.xy.y, zs}, m, A.diameter});
        out_.branches.push_back({{B.xy.x, B.xy.y, zs}, m, B.diameter});
        Pillar& a = out_.pillars[static_cast<size_t>(p.i)];
        Pillar& b = out_.pillars[static_cast<size_t>(p.j)];
        a.merged = b.merged = true;
        a.bottom = zs;
        b.bottom = zs;
        out_.pillars.push_back(C);  // A and B are not used past here: the vector may have moved
        const int c = static_cast<int>(out_.pillars.size()) - 1;
        for (int q = 0; q < c; ++q) inReach(q, c);
    }
}

void Builder::raft() {
    if (cfg_.raft == RaftStyle::None) return;
    linkRaft(out_);
}

thread_local const std::vector<int>* Builder::t_own_details = nullptr;
thread_local bool Builder::t_beside_mouths = false;

Builder::Ahead Builder::workOut(const SupportPoint& p, bool to_the_end) const {
    const OwnDetails own(cfg_, p);
    // As supportTip goes, up to what depends on the supports built before it.
    Ahead a;
    a.head = placeHead(p, a.h, a.drop_ok);
    if (!a.head) return a;
    if (headBottom(a.h) < 0) {
        a.plate = a.sure = true;  // settled in order (it may be reported)
        return a;
    }
    const double shaft_r = a.h.spec.shaft_diameter / 2;
    a.room = a.drop_ok ? footRoom(a.h.junction.xy(), shaft_r) : 0;
    if (a.drop_ok && a.room >= 2 * shaft_r - 1e-9) {
        a.roomier = roomierDrop(a.h.junction, shaft_r, a.roomier_end, a.roomier_foot);
        a.sure = true;
        return a;
    }
    a.route = groundRoute(a.h.junction, shaft_r, cfg_.max_route_length, a.route_end);
    if (a.route) {
        a.route_room = footRoom(a.route_end.xy(), shaft_r);
        a.sure = true;
        return a;
    }
    if (a.drop_ok) {
        // A straight foot, unless that would be in a slot.
        a.sure = !inDetail({a.h.junction.x, a.h.junction.y, out_.raft_top}, shaft_r);
        if (a.sure || !to_the_end) return a;
    }
    a.stand = modelStand(a.h.junction, a.h.spec.shaft_diameter / 2, a.stand_top, a.foot, a.foot_n, &a.stand_in_zone);
    a.sure = a.stand;
    return a;
}

bool Builder::supportTip(const SupportPoint& p, int pi, const char*& why, const Ahead* ahead) {
    const OwnDetails own(cfg_, p);
    Head h;
    bool drop_ok = false;
    if (ahead) {
        h = ahead->h;
        drop_ok = ahead->drop_ok;
    }
    if (ahead ? !ahead->head : !placeHead(p, h, drop_ok)) {
        why = "head_blocked";
        return false;
    }
    h.point = pi;
    const int hi = static_cast<int>(out_.heads.size());
    out_.heads.push_back(h);
    if (headBottom(h) < 0) {
        // Its head alone would reach through the plate, let alone a
        // pillar under it: it stands on the plate.
        Head& ph = out_.heads.back();
        ph.on_plate = true;
        settlePlateHead(p, ph);
        ph.junction = plateHead(ph, nullptr, cfg_.quality);
        return true;
    }
    if (attachToPillar(hi)) return true;
    // Straight down, on a foot as wide as the room beside the model allows.
    const double shaft_r = h.spec.shaft_diameter / 2;
    const double room = ahead ? ahead->room : drop_ok ? footRoom(h.junction.xy(), shaft_r) : 0;
    if (drop_ok && room >= 2 * shaft_r - 1e-9) {
        // Straight down, unless that runs close beside the model and a short
        // route reaches a drop with more room.
        Vec3 end;
        double foot = 0;
        if (ahead ? ahead->roomier : roomierDrop(h.junction, shaft_r, end, foot)) {
            if (ahead) end = ahead->roomier_end, foot = ahead->roomier_foot;
            routedPillar(hi, end, foot);
            return true;
        }
        newPillar(hi, false);
        out_.pillars.back().base_diameter = std::min(cfg_.base_diameter, room);
        return true;
    }
    Vec3 route_end;
    if (ahead) route_end = ahead->route_end;
    if (ahead ? ahead->route : groundRoute(h.junction, shaft_r, cfg_.max_route_length, route_end)) {
        // Diagonal bridge to a new pillar standing where the drop is clear.
        routedPillar(hi, route_end, ahead ? ahead->route_room : footRoom(route_end.xy(), shaft_r));
        return true;
    }
    if (drop_ok && !inDetail({h.junction.x, h.junction.y, out_.raft_top}, shaft_r)) {
        // Its shaft is clear but nowhere in reach has room for a foot (the
        // model is right beside it down at the plate): a straight foot, at
        // the shaft's own gap, and it is reported. Never in a hole kept clear
        // by the plate, or a slot: there it goes another way, or is dropped.
        newPillar(hi, false);
        out_.pillars.back().base_diameter = h.spec.shaft_diameter;
        std::ostringstream m;
        m << "support's foot stands " << room / 2 + footGap() - shaft_r << " mm or less from the model on the "
          << "plate; the first layers cure wider than drawn, so it may stick to the model there";
        warn("foot_near_model", m.str(), {h.junction.x, h.junction.y, out_.raft_top});
        return true;
    }
    // Its junction lies in the junction of a head that has a way down: a
    // support standing on the model here would print fused to that one, and
    // being the shorter and stiffer of the two it would be pulled by both
    // tips on a foot made for one. It goes down the same way instead.
    if (shareJunction(hi)) return true;
    // Stand on the model below: straight down, or on the nearest spot a
    // short walk reaches where the shaft clears the model.
    Vec3 stand, foot, foot_n;
    bool in_zone = false;
    if (ahead) {
        stand = ahead->stand_top;
        foot = ahead->foot;
        foot_n = ahead->foot_n;
        in_zone = ahead->stand_in_zone;
    }
    if (ahead ? ahead->stand : modelStand(h.junction, h.spec.shaft_diameter / 2, stand, foot, foot_n, &in_zone)) {
        // Where another support already stands on that spot, this tip joins
        // it: two feet on one spot are one foot, and it would carry both
        // tips on a contact made for one.
        if (const int there = standsOnSpot(foot); there >= 0 && joinOnModel(hi, there, stand)) return true;
        const bool walked = distance(stand, h.junction) > 1e-9;
        if (walked) out_.bridges.push_back({h.junction, stand, h.spec.shaft_diameter});
        newPillar(hi, true, foot, foot_n, &stand);
        if (walked) out_.pillars.back().bridges = 1;
        std::ostringstream m;
        m << "support stands on the model (drop " << stand.z - foot.z << " mm); leaves a mark on an upper surface";
        warn("anchor_on_model", m.str(), foot);
        if (in_zone)
            warn("support_in_zone",
                 "a support stands on the model inside a no-tip zone: no spot outside it was within reach, nor a way "
                 "down to the raft",
                 foot);
        return true;
    }
    out_.heads.pop_back();
    why = "no_route";
    return false;
}

bool Builder::samePiece(const Vec3& a, const Vec3& b, const Vec3& n) const {
    // Just inside the model behind the face, all the way from one contact to the other.
    const Vec3 in = normalized(n) * -0.03;
    const int steps = std::max(2, static_cast<int>(std::ceil(distance(a, b) / 0.1)));
    for (int i = 0; i <= steps; ++i) {
        const Vec3 q = a + (b - a) * (static_cast<double>(i) / steps) + in;
        const ClosestPoint c = tree_.closest(q);
        if (c.face < 0 || dot(q - c.point, mesh_.faceNormal(static_cast<size_t>(c.face))) > 0) return false;
    }
    return true;
}

std::vector<Builder::Try> Builder::triesFor(const SupportPoint& p) const {
    // A smaller head is narrower, and so is its shaft: it may find a way down
    // where the planned size found none (beside a wall, inside a cup). Better
    // a smaller tip than none: the planner counted on one here.
    // The planned size (but not where it was planned: tried already), then 0.4 and 0.3 mm below it.
    std::vector<double> sizes{p.tip_diameter};
    for (const double d : {0.4, 0.3})
        if (d < sizes.back() - 1e-9) sizes.push_back(d);
    std::vector<Try> out;
    const auto atSizes = [&](const SupportPoint& at, double moved) {
        for (const double d : sizes) {
            if (moved == 0 && d == p.tip_diameter) continue;
            SupportPoint q = at;
            q.tip_diameter = d;
            out.push_back({q, moved});
        }
    };
    atSizes(p, 0);
    // Then the same face a little way off, nearest first: within a tip's
    // reach of where it was planned, so it still holds what it was for.
    const Vec3 n = normalized(p.normal);
    const Vec3 a = normalized(std::abs(n.z) < 0.9 ? cross(n, Vec3{0, 0, 1}) : cross(n, Vec3{1, 0, 0}));
    const Vec3 b = cross(n, a);
    // A tip planned inside a zone (a hand tip, which wins over it) may move about in it; any other keeps out.
    const bool planned_in_zone = tipInZone(p.pos, n);
    for (const double r : {0.5, 1.0, 1.5})
        for (int k = 0; k < 8; ++k) {
            const double ang = k * 3.14159265358979323846 / 4;
            const Vec3 off = (a * std::cos(ang) + b * std::sin(ang)) * r;
            const auto hit = tree_.raycast(p.pos + off + n * 0.6, n * -1.0, 1.2);
            if (!hit) continue;
            const Vec3 hn = mesh_.faceNormal(static_cast<size_t>(hit->face));
            // The same face, still facing down.
            if (dot(hn, n) < 0.8 || hn.z > -0.2) continue;
            if (!planned_in_zone && tipInZone(hit->point, hn)) continue;
            // What starts in mid-air is held only by a tip on it: an island's tip moves along its own piece,
            // never across a gap onto another, and stays on the layer where it starts (a face a layer higher,
            // even joined to it, leaves that first layer with nothing under it).
            if (p.category == PointCategory::Island &&
                (std::abs(hit->point.z - p.pos.z) > 0.02 || !samePiece(p.pos, hit->point, n)))
                continue;
            SupportPoint q = p;
            q.pos = hit->point;
            q.normal = hn;
            atSizes(q, distance(q.pos, p.pos));
        }
    return out;
}

bool Builder::supportSmallerOrMoved(const SupportPoint& p, int pi, Tries* known) {
    // Each try in turn, the first that finds a way taken. What a try works out of the model alone is worked
    // out ahead where it was (run), and otherwise here, the next few side by side; only joining it to the
    // supports already made goes one at a time.
    Tries own;
    Tries& t = known && !known->list.empty() ? *known : own;
    if (t.list.empty()) t.list = triesFor(p);
    for (size_t i = 0; i < t.list.size(); ++i) {
        if (i == t.ahead.size()) {
            const size_t to = std::min(t.list.size(), i + resolveThreads(0));
            t.ahead.resize(to);
            parallelFor(to - i, 0, [&](size_t k) { t.ahead[i + k] = workOut(t.list[i + k].q, true); });
        }
        const char* w = nullptr;
        if (!supportTip(t.list[i].q, pi, w, &t.ahead[i])) continue;
        Head& h = out_.heads.back();
        h.smaller = t.list[i].q.tip_diameter < p.tip_diameter - 1e-9;
        h.moved = t.list[i].moved;
        out_.smaller_heads += h.smaller;
        out_.moved_heads += t.list[i].moved > 0;
        return true;
    }
    return false;
}

SupportTree Builder::run(const std::vector<SupportPoint>& pts, const JobControl& ctl) {
    // Highest points first: their pillars are the longest and lower heads
    // bridge into them.
    std::vector<int> order(pts.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return pts[a].pos.z > pts[b].pos.z; });
    const double np = static_cast<double>(std::max<size_t>(order.size(), 1));
    // Each tip's own work first, side by side (the most of it). A tip that
    // may find no way down, unless the supports made before it give it one,
    // has its smaller and moved tries worked out too, as far as the first
    // sure of a way: the join goes no further than that...
    std::vector<Ahead> ahead(pts.size());
    std::vector<Tries> tries(pts.size());
    std::atomic<size_t> worked{0};
    parallelFor(order.size(), 0, [&](size_t k) {
        ctl.check();
        const size_t pi = static_cast<size_t>(order[k]);
        ahead[pi] = workOut(pts[pi]);
        if (!ahead[pi].sure) {
            Tries& t = tries[pi];
            t.list = triesFor(pts[pi]);
            for (const Try& one : t.list) {
                t.ahead.push_back(workOut(one.q, true));
                if (t.ahead.back().sure) break;
            }
        }
        if ((++worked & 15) == 0) ctl.report("tree", 0.5 * static_cast<double>(worked) / np);
    });
    // ...then joined in order, highest first.
    size_t done = 0;
    for (int pi : order) {
        if ((done++ & 15) == 0) ctl.step("tree", 0.5 + 0.2 * static_cast<double>(done) / np);
        const SupportPoint& p = pts[pi];
        const char* why = nullptr;
        if (supportTip(p, pi, why, &ahead[static_cast<size_t>(pi)])) continue;
        if (supportSmallerOrMoved(p, pi, &tries[static_cast<size_t>(pi)])) continue;
        // An island with no way down at its place nor along its own piece: beside a slot's opening (OwnDetails).
        if (p.category == PointCategory::Island && cfg_.details) {
            t_beside_mouths = true;
            const char* w = nullptr;
            const bool held = supportTip(p, pi, w);
            t_beside_mouths = false;
            if (held) {
                out_.heads.back().beside_mouth = true;
                continue;
            }
        }
        // No head at all: a short column to the model just below, if there is one.
        if (std::string(why) == "head_blocked" && placeStub(p, pi)) continue;
        ++out_.dropped_points;
        // Kept out by a slot or hole alone: with the details set aside, a head fits.
        bool kept_clear = false;
        if (std::string(why) == "head_blocked" && cfg_.details) {
            const OwnDetails own(cfg_, p);
            Head h;
            bool d = false;
            ignore_details_ = true;
            kept_clear = placeHead(p, h, d);
            ignore_details_ = false;
        }
        if (kept_clear) {
            out_.kept_clear.push_back(pi);
            warn("kept_clear", "a head fits only in a slot or under its opening, which supports keep out of; point "
                               "left out", p.pos);
        } else if (std::string(why) == "head_blocked") {
            warn("head_blocked", "no collision-free head direction; point dropped", p.pos);
        } else {
            warn("no_route", "head has no clear path to the raft or a short drop onto the model; point dropped", p.pos);
        }
    }
    ctl.step("tree", 0.7);
    foldColumns();
    mergePillars();
    ctl.step("tree", 0.85);
    brace();
    ctl.step("tree", 0.95);
    raft();
    ctl.report("tree", 1);
    return std::move(out_);
}

}  // namespace

double tipPenetration(double tip_d, const TreeConfig& cfg) { return penetrationFor(tip_d, cfg); }

double bottomLayerGap(double gap, double light_ratio) {
    if (!(light_ratio > 1)) return gap;
    return gap * (1 + std::log(light_ratio) / std::log(kSpillContrast));
}

std::vector<double> supportLengthsOnModel(const TriangleMesh& model, const std::vector<SupportPoint>& points,
                                          const TreeConfig& cfg, double min_raft_thickness, const JobControl& ctl) {
    std::vector<double> len(points.size(), 0.0);
    if (points.empty()) return len;
    const SupportTree tree = buildSupportTree(model, points, cfg, min_raft_thickness, ctl);
    auto at = [&](int head) -> double* {
        const int pt = tree.heads[static_cast<size_t>(head)].point;
        return pt >= 0 && static_cast<size_t>(pt) < len.size() ? &len[static_cast<size_t>(pt)] : nullptr;
    };
    for (const Pillar& P : tree.pillars) {
        if (!P.on_model) continue;
        const double foot = P.foot_tip > 0 ? cfg.head_length * P.diameter / P.foot_tip : 0.0;
        for (int h : P.heads)
            if (double* l = at(h)) *l = std::max(0.0, tree.heads[static_cast<size_t>(h)].contact.z - P.anchor_contact.z) + foot;
    }
    // A short column from the model just below: tip to where it lands.
    for (size_t h = 0; h < tree.heads.size(); ++h)
        if (tree.heads[h].stub)
            if (double* l = at(static_cast<int>(h))) *l = distance(tree.heads[h].contact, tree.heads[h].junction);
    return len;
}

void splitByTree(const SupportTree& tree, const std::vector<SupportPoint>& points, std::vector<SupportPoint>& built,
                 std::vector<SupportPoint>& dropped) {
    std::vector<char> has_head(points.size(), 0);
    for (const Head& h : tree.heads)
        if (h.point >= 0 && static_cast<size_t>(h.point) < points.size()) has_head[h.point] = 1;
    built.clear();
    dropped.clear();
    for (size_t i = 0; i < points.size(); ++i) (has_head[i] ? built : dropped).push_back(points[i]);
}

void splitByFooting(const SupportTree& tree, const std::vector<SupportPoint>& points,
                    std::vector<SupportPoint>& from_raft, std::vector<TiedTip>& tied) {
    // A head on a pillar that stands on the model is tied; every other head
    // reaches the raft (through its own pillar, a bridge or a trunk) or the plate.
    std::vector<int> foot_of(tree.heads.size(), -1);
    for (size_t pi = 0; pi < tree.pillars.size(); ++pi)
        if (tree.pillars[pi].on_model)
            for (int h : tree.pillars[pi].heads)
                if (h >= 0 && static_cast<size_t>(h) < foot_of.size()) foot_of[h] = static_cast<int>(pi);
    from_raft.clear();
    tied.clear();
    for (size_t hi = 0; hi < tree.heads.size(); ++hi) {
        const int pt = tree.heads[hi].point;
        if (pt < 0 || static_cast<size_t>(pt) >= points.size()) continue;
        if (tree.heads[hi].stub) tied.push_back({points[pt], tree.heads[hi].junction});
        else if (foot_of[hi] >= 0) tied.push_back({points[pt], tree.pillars[foot_of[hi]].anchor_contact});
        else from_raft.push_back(points[pt]);
    }
}

double SupportTree::fullRaftInset(const TreeConfig& cfg) const {
    // 45°: as far in as the slab is thick, but never past the brim and margin,
    // so each trunk's foot stays on the top.
    return std::max(0.0, std::min(raft_top, cfg.pad_brim + cfg.full_raft_margin));
}

Paths SupportTree::fullRaftOutline(const TreeConfig& cfg, double inset) const {
    if (cfg.raft != RaftStyle::Full || cfg.raft_spec) return {};
    const double r = cfg.base_diameter / 2 + cfg.pad_brim + cfg.full_raft_margin;
    const int n = std::max(16, cfg.quality.segments(r));
    Paths discs;
    for (const Pillar& P : pillars) {
        if (P.on_model || P.merged) continue;
        Path d;
        for (int i = 0; i < n; ++i) {
            const double a = 2 * kPi * i / n;
            d.push_back(toPoint({P.xy.x + r * std::cos(a), P.xy.y + r * std::sin(a)}));
        }
        discs.push_back(std::move(d));
    }
    if (discs.empty()) return {};
    Paths u = unionNonZero(discs);
    // Closing: fill gaps narrower than full_raft_gap, so the slab follows the
    // supports' footprint instead of spanning empty plate.
    if (cfg.full_raft_gap > 0) u = offset(offset(u, cfg.full_raft_gap / 2), -cfg.full_raft_gap / 2);
    // Closing and simplifying can leave a hair-thin spur of no area: drop
    // anything too small to be a pad (it would print as a loose piece).
    auto tidy = [](Paths p) {
        p.erase(std::remove_if(p.begin(), p.end(), [](const Path& q) { return std::abs(area(q)) < 0.5; }), p.end());
        return p;
    };
    u = tidy(simplify(u, 0.02));
    if (inset > 0) u = tidy(simplify(offset(u, -inset), 0.02));
    return u;
}

namespace {

// The legacy Full raft's slab: stacked prisms of the outline, each pulled in a
// little more than the one below, a ~45° edge for the scraper. They overlap
// the cones and links; the slicer fills overlaps as a union.
void appendFullSlab(TriangleMesh& m, const SupportTree& t, const TreeConfig& cfg) {
    const double inset = t.fullRaftInset(cfg);
    const int steps = std::max(1, static_cast<int>(std::ceil(t.raft_top / 0.2 - 1e-9)));
    const double h = t.raft_top / steps;
    for (int k = 0; k < steps; ++k) {
        const double z0 = k * h;
        const Paths outline = t.fullRaftOutline(cfg, inset * z0 / t.raft_top);
        for (const ExPolygon& ex : toExPolygons(outline)) {
            std::vector<std::vector<Vec2>> polys;
            auto add = [&](const Path& p) {
                std::vector<Vec2> v;
                for (const Point64& q : p) v.push_back(toVec(q));
                polys.push_back(std::move(v));
            };
            add(ex.contour);
            for (const Path& hole : ex.holes) add(hole);
            const ops::Solid prism = ops::extrude(polys, h);
            if (!prism.valid() || prism.empty()) continue;
            TriangleMesh pm = prism.toMesh();
            for (Vec3& v : pm.vertices) v.z += z0;
            m.append(pm);
        }
    }
}

// The legacy rafts' links: flat bars from the plate up, so the raft's first
// layers are already one piece.
void appendLinks(TriangleMesh& m, const SupportTree& t, const TreeConfig& cfg) {
    for (const Rod& r : t.raft_links) {
        const Vec2 a = r.a.xy(), b = r.b.xy();
        const Vec2 d = normalized(b - a);
        const Vec2 n{-d.y * cfg.link_width / 2, d.x * cfg.link_width / 2};
        const double z1 = t.raft_top * 0.8;
        const Vec3 v[8] = {{a.x - n.x, a.y - n.y, 0},  {b.x - n.x, b.y - n.y, 0},  {b.x + n.x, b.y + n.y, 0},
                           {a.x + n.x, a.y + n.y, 0},  {a.x - n.x, a.y - n.y, z1}, {b.x - n.x, b.y - n.y, z1},
                           {b.x + n.x, b.y + n.y, z1}, {a.x + n.x, a.y + n.y, z1}};
        appendHexahedron(m, v);
    }
}

// A legacy pad under a trunk's foot: its radius at the plate.
double padRadius(const TreeConfig& cfg) { return cfg.base_diameter / 2 + cfg.pad_brim; }

}  // namespace

TriangleMesh SupportTree::mesh(const TreeConfig& cfg, bool with_raft) const {
    TriangleMesh m;
    const GeometryQuality& q = cfg.quality;
    // The joint balls: under each head, at the top and merged bottom of each
    // pillar, at the far end of each bridge and branch, where a pillar stands
    // on the model. Where one is the same ball as one drawn before it (a
    // pillar's top on its head's joint), it is the same triangles again: it
    // isn't drawn. (One wholly inside a bigger one is: leaving it out moves
    // where outlines meet by a rounding, and with it the print file.)
    struct Ball {
        Vec3 c;
        double r;
    };
    std::vector<Ball> balls;  // in the order they are drawn below
    std::vector<PinheadSpec> foot_spec(pillars.size());
    for (const Head& h : heads)
        if (!h.stub && !h.on_plate) balls.push_back({pinheadJunction(h.contact, h.dir, h.spec), h.spec.shaft_diameter / 2});
    for (const Rod& r : bridges) balls.push_back({r.b, r.diameter / 2});
    for (size_t i = 0; i < pillars.size(); ++i) {
        const Pillar& P = pillars[i];
        balls.push_back({{P.xy.x, P.xy.y, P.top}, P.diameter / 2});
        if (P.merged) {
            balls.push_back({{P.xy.x, P.xy.y, P.bottom}, P.diameter / 2});
        } else if (P.on_model) {
            // Reversed pinhead: a contact as wide as the tip above, sunk as deep
            // into the surface below (it is pulled as hard as the tip is).
            PinheadSpec& a = foot_spec[i];
            a.tip_diameter = P.foot_tip;
            a.penetration = penetrationFor(P.foot_tip, cfg);
            // Junction of the reversed head lands on the pillar bottom.
            a.head_length = std::max(0.1, P.bottom - P.anchor_contact.z - (a.tip_diameter - a.penetration) - P.diameter / 2);
            a.shaft_diameter = P.diameter;
            balls.push_back({pinheadJunction(P.anchor_contact, {0, 0, 1}, a), P.diameter / 2});
        }
    }
    for (const Rod& r : branches) balls.push_back({r.b, r.diameter / 2});
    std::vector<char> skip(balls.size(), 0);
    std::set<std::array<double, 4>> seen;
    for (size_t i = 0; i < balls.size(); ++i)
        if (!seen.insert({balls[i].c.x, balls[i].c.y, balls[i].c.z, balls[i].r}).second) skip[i] = 1;
    size_t at = 0;
    auto ball = [&](const Vec3& c, double r) {
        if (!skip[at++]) appendSphere(m, c, r, q.segments(r));
    };
    for (const Head& h : heads) {
        if (h.stub) continue;  // drawn as its column, below
        if (h.on_plate)
            plateHead(h, &m, q);
        else {
            PinheadSpec s = h.spec;
            for (const auto& n : cfg.neck_table)
                if (std::abs(n[0] - s.tip_diameter) < 0.026) s.neck_back = n[1], s.neck_ratio = n[2];
            appendPinhead(m, h.contact, h.dir, s, q, !skip[at++]);
        }
    }
    for (const Rod& r : stubs) appendFrustum(m, r.a, r.diameter / 2, r.b, r.diameter / 2, q.segments(r.diameter / 2));
    for (const Rod& r : bridges) {
        appendFrustum(m, r.a, r.diameter / 2, r.b, r.diameter / 2, q.segments(r.diameter / 2));
        ball(r.b, r.diameter / 2);
    }
    for (size_t i = 0; i < pillars.size(); ++i) {
        const Pillar& P = pillars[i];
        const Vec3 top{P.xy.x, P.xy.y, P.top}, bottom{P.xy.x, P.xy.y, P.bottom};
        appendShaft(m, top, bottom, P.diameter, q, !skip[at++]);
        if (P.merged) {
            ball(bottom, P.diameter / 2);
        } else if (P.on_model) {
            appendPinhead(m, P.anchor_contact, {0, 0, 1}, foot_spec[i], q, !skip[at++]);
        } else {
            const double base = P.base_diameter > 0 ? std::max(P.base_diameter, P.diameter) : cfg.base_diameter;
            appendBaseCone(m, bottom, P.diameter, base, std::max(0.0, raft_top - 0.1), q);
            if (with_raft && cfg.raft == RaftStyle::Pads && !cfg.raft_spec) {  // (Full has one slab for all, below)
                const double r = padRadius(cfg);
                appendFrustum(m, {P.xy.x, P.xy.y, 0}, r, {P.xy.x, P.xy.y, raft_top}, std::max(0.5, r - 0.4),
                              q.segments(r));
            }
        }
    }
    for (const Rod& r : braces) appendFrustum(m, r.a, r.diameter / 2, r.b, r.diameter / 2, q.segments(r.diameter / 2));
    for (const Rod& r : branches) {
        appendFrustum(m, r.a, r.diameter / 2, r.b, r.diameter / 2, q.segments(r.diameter / 2));
        ball(r.b, r.diameter / 2);
    }
    if (!with_raft) return m;
    if (cfg.raft == RaftStyle::Full && raft_top > 0 && !cfg.raft_spec) appendFullSlab(m, *this, cfg);
    if (cfg.raft_spec) {  // the Raft page's raft: built in layers, its bars with it
        if (raft_top > 0) appendSpecRaft(m, *this, cfg);
        return m;
    }
    appendLinks(m, *this, cfg);
    return m;
}

TriangleMesh SupportTree::raftMesh(const TreeConfig& cfg) const {
    TriangleMesh m;
    if (cfg.raft == RaftStyle::None || raft_top <= 0) return m;
    if (cfg.raft_spec) {
        appendSpecRaft(m, *this, cfg);
        return m;
    }
    if (cfg.raft == RaftStyle::Pads) {
        const double r = padRadius(cfg);
        for (const Pillar& P : pillars)
            if (!P.merged && !P.on_model)
                appendFrustum(m, {P.xy.x, P.xy.y, 0}, r, {P.xy.x, P.xy.y, raft_top}, std::max(0.5, r - 0.4),
                              cfg.quality.segments(r));
    } else {
        appendFullSlab(m, *this, cfg);
    }
    appendLinks(m, *this, cfg);
    return m;
}

Paths SupportTree::raftFootprint(const TreeConfig& cfg) const {
    if (cfg.raft == RaftStyle::None || raft_top <= 0) return {};
    if (cfg.raft_spec) return specRaftShape(*this, cfg).base;
    Paths parts = cfg.raft == RaftStyle::Full ? fullRaftOutline(cfg, 0) : Paths{};
    if (cfg.raft == RaftStyle::Pads) {
        const double r = padRadius(cfg);
        const int n = std::max(16, cfg.quality.segments(r));
        for (const Pillar& P : pillars) {
            if (P.merged || P.on_model) continue;
            Path d;
            for (int i = 0; i < n; ++i) {
                const double a = 2 * kPi * i / n;
                d.push_back(toPoint({P.xy.x + r * std::cos(a), P.xy.y + r * std::sin(a)}));
            }
            parts.push_back(std::move(d));
        }
    }
    for (const Rod& l : raft_links) {
        const Vec2 a = l.a.xy(), b = l.b.xy();
        const Vec2 d = normalized(b - a);
        const Vec2 n{-d.y * cfg.link_width / 2, d.x * cfg.link_width / 2};
        parts.push_back({toPoint(a - n), toPoint(b - n), toPoint(b + n), toPoint(a + n)});
    }
    return unionNonZero(parts);
}

void linkRaft(SupportTree& t) {
    t.raft_links.clear();
    // Join pads along a minimum spanning tree so the raft is one piece.
    std::vector<int> idx;
    for (size_t i = 0; i < t.pillars.size(); ++i)
        if (!t.pillars[i].on_model && !t.pillars[i].merged) idx.push_back(static_cast<int>(i));
    const size_t n = idx.size();
    if (n < 2) return;
    std::vector<double> best(n, 1e300);
    std::vector<int> parent(n, -1);
    std::vector<char> in(n, 0);
    best[0] = 0;
    for (size_t it = 0; it < n; ++it) {
        int u = -1;
        for (size_t i = 0; i < n; ++i)
            if (!in[i] && (u < 0 || best[i] < best[u])) u = static_cast<int>(i);
        in[u] = 1;
        for (size_t v = 0; v < n; ++v) {
            if (in[v]) continue;
            const double d = distance(t.pillars[idx[u]].xy, t.pillars[idx[v]].xy);
            if (d < best[v]) { best[v] = d; parent[v] = u; }
        }
    }
    const double zc = t.raft_top / 2;
    for (size_t v = 1; v < n; ++v) {
        const Vec2 a = t.pillars[idx[parent[v]]].xy, b = t.pillars[idx[v]].xy;
        t.raft_links.push_back({{a.x, a.y, zc}, {b.x, b.y, zc}, t.raft_top * 0.9});
    }
}

void appendTree(SupportTree& into, const SupportTree& from, int point_offset) {
    const int head_offset = static_cast<int>(into.heads.size());
    for (Head h : from.heads) {
        if (h.point >= 0) h.point += point_offset;
        into.heads.push_back(h);
    }
    for (Pillar P : from.pillars) {
        for (int& h : P.heads) h += head_offset;
        into.pillars.push_back(std::move(P));
    }
    auto more = [](std::vector<Rod>& a, const std::vector<Rod>& b) { a.insert(a.end(), b.begin(), b.end()); };
    more(into.bridges, from.bridges);
    more(into.braces, from.braces);
    more(into.branches, from.branches);
    more(into.stubs, from.stubs);
    more(into.raft_links, from.raft_links);
    into.warnings.insert(into.warnings.end(), from.warnings.begin(), from.warnings.end());
    into.raft_top = std::max(into.raft_top, from.raft_top);
    into.dropped_points += from.dropped_points;
    into.smaller_heads += from.smaller_heads;
    into.moved_heads += from.moved_heads;
    into.braces_skipped_trap += from.braces_skipped_trap;
    into.folded += from.folded;
}

SupportTree buildSupportTree(const TriangleMesh& model, const std::vector<SupportPoint>& points, const TreeConfig& cfg,
                             double min_raft_thickness, const JobControl& ctl) {
    Builder b(model, cfg, min_raft_thickness);
    return b.run(points, ctl);
}

SupportTree buildSupportTree(const TriangleMesh& model, const AabbTree& index, const std::vector<SupportPoint>& points,
                             const TreeConfig& cfg, double min_raft_thickness, const JobControl& ctl) {
    Builder b(model, cfg, min_raft_thickness, &index);
    return b.run(points, ctl);
}

}  // namespace fruit
