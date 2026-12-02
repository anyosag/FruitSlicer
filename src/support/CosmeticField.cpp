// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "support/CosmeticField.h"

#include <algorithm>
#include <cmath>
#include <map>

namespace fruit {

CosmeticSpec CosmeticSpec::fromJson(const nlohmann::json& j) {
    CosmeticSpec s;
    if (j.contains("keep_out"))
        for (const auto& b : j.at("keep_out")) {
            BBox3 box;
            box.extend({b.at("min")[0].get<double>(), b.at("min")[1].get<double>(), b.at("min")[2].get<double>()});
            box.extend({b.at("max")[0].get<double>(), b.at("max")[1].get<double>(), b.at("max")[2].get<double>()});
            s.keep_out_boxes.push_back(box);
        }
    if (j.contains("visible_from"))
        for (const auto& v : j.at("visible_from"))
            s.visible_from.push_back(normalized(Vec3{v[0].get<double>(), v[1].get<double>(), v[2].get<double>()}));
    if (j.contains("visible_cos")) s.visible_cos = j.at("visible_cos").get<double>();
    return s;
}

uint64_t SharpEdgeIndex::key(int64_t x, int64_t y, int64_t z) const {
    const uint64_t ux = static_cast<uint64_t>(x + (1 << 20)) & 0x1FFFFF;
    const uint64_t uy = static_cast<uint64_t>(y + (1 << 20)) & 0x1FFFFF;
    const uint64_t uz = static_cast<uint64_t>(z + (1 << 20)) & 0x1FFFFF;
    return (ux << 42) | (uy << 21) | uz;
}

SharpEdgeIndex::SharpEdgeIndex(const TriangleMesh& mesh, double angle_deg, double cell) : cell_(cell) {
    // Edge -> adjacent faces.
    std::map<std::pair<int32_t, int32_t>, std::vector<int32_t>> edge_faces;
    for (size_t f = 0; f < mesh.faces.size(); ++f)
        for (int e = 0; e < 3; ++e) {
            int32_t a = mesh.faces[f][e], b = mesh.faces[f][(e + 1) % 3];
            if (a > b) std::swap(a, b);
            edge_faces[{a, b}].push_back(static_cast<int32_t>(f));
        }
    const double cos_t = std::cos(deg2rad(angle_deg));
    for (const auto& [e, fs] : edge_faces) {
        bool sharp = fs.size() != 2;  // boundary / non-manifold edges count as sharp
        if (!sharp) sharp = dot(mesh.faceNormal(fs[0]), mesh.faceNormal(fs[1])) < cos_t;
        if (!sharp) continue;
        // Inside: the second face's far corner lies on the first face's outer side (it rises from it).
        bool inside = false;
        const Vec3 n0 = mesh.faceNormal(static_cast<size_t>(fs[0]));
        const Vec3 n1 = fs.size() > 1 ? mesh.faceNormal(static_cast<size_t>(fs[1])) : n0;
        if (fs.size() == 2) {
            const auto& f1 = mesh.faces[static_cast<size_t>(fs[1])];
            int32_t c = f1[0];
            for (int k = 0; k < 3; ++k)
                if (f1[k] != e.first && f1[k] != e.second) c = f1[k];
            inside = dot(mesh.faceNormal(fs[0]), mesh.vertices[static_cast<size_t>(c)] - mesh.vertices[e.first]) > 1e-9;
        }
        // Split long edges so each piece touches only a few grid cells.
        const Vec3 a = mesh.vertices[e.first], b = mesh.vertices[e.second];
        const int pieces = std::max(1, static_cast<int>(std::ceil(fruit::distance(a, b) / cell_)));
        for (int k = 0; k < pieces; ++k)
            segs_.push_back({a + (b - a) * (double(k) / pieces), a + (b - a) * (double(k + 1) / pieces), inside, n0, n1});
    }
    for (size_t i = 0; i < segs_.size(); ++i) {
        const Vec3 lo = min(segs_[i].a, segs_[i].b), hi = max(segs_[i].a, segs_[i].b);
        for (int64_t x = static_cast<int64_t>(std::floor(lo.x / cell_)); x <= static_cast<int64_t>(std::floor(hi.x / cell_)); ++x)
            for (int64_t y = static_cast<int64_t>(std::floor(lo.y / cell_)); y <= static_cast<int64_t>(std::floor(hi.y / cell_)); ++y)
                for (int64_t z = static_cast<int64_t>(std::floor(lo.z / cell_)); z <= static_cast<int64_t>(std::floor(hi.z / cell_)); ++z)
                    cells_.emplace_back(key(x, y, z), static_cast<int32_t>(i));
    }
    std::sort(cells_.begin(), cells_.end());
}

static Vec3 segClosest(const Vec3& p, const Vec3& a, const Vec3& b) {
    const Vec3 ab = b - a;
    const double l2 = norm2(ab);
    const double t = l2 > 0 ? std::clamp(dot(p - a, ab) / l2, 0.0, 1.0) : 0.0;
    return a + ab * t;
}

double SharpEdgeIndex::distance(const Vec3& p, double limit, EdgeSide side, const Vec3* face) const {
    return nearest(p, limit, nullptr, side, face);
}

double SharpEdgeIndex::nearest(const Vec3& p, double limit, Vec3* at, EdgeSide side, const Vec3* face) const {
    if (segs_.empty()) return limit;
    double best = limit;
    const int64_t r = static_cast<int64_t>(std::ceil(limit / cell_));
    const int64_t cx = static_cast<int64_t>(std::floor(p.x / cell_));
    const int64_t cy = static_cast<int64_t>(std::floor(p.y / cell_));
    const int64_t cz = static_cast<int64_t>(std::floor(p.z / cell_));
    for (int64_t x = cx - r; x <= cx + r; ++x)
        for (int64_t y = cy - r; y <= cy + r; ++y)
            for (int64_t z = cz - r; z <= cz + r; ++z) {
                const uint64_t k = key(x, y, z);
                auto it = std::lower_bound(cells_.begin(), cells_.end(), std::make_pair(k, int32_t{-1}));
                for (; it != cells_.end() && it->first == k; ++it) {
                    const Seg& sg = segs_[static_cast<size_t>(it->second)];
                    if (side != EdgeSide::Both && sg.inside != (side == EdgeSide::Inside)) continue;
                    if (face && dot(sg.n0, *face) < 0.8 && dot(sg.n1, *face) < 0.8) continue;
                    const Vec3 c = segClosest(p, sg.a, sg.b);
                    const double d = norm(p - c);
                    if (d < best) {
                        best = d;
                        if (at) *at = c;
                    }
                }
            }
    return best;
}

bool CostField::isCosmetic(const Vec3& p, const Vec3& n) const {
    if (!cosmetic) return false;
    for (const auto& b : cosmetic->keep_out_boxes)
        if (p.x >= b.min.x && p.x <= b.max.x && p.y >= b.min.y && p.y <= b.max.y && p.z >= b.min.z && p.z <= b.max.z)
            return true;
    for (const auto& v : cosmetic->visible_from)
        if (dot(n, v) > cosmetic->visible_cos) return true;
    return false;
}

bool CostField::nearEdge(const Vec3& p, double tip_radius) const {
    if (!edges) return false;
    const double lim = tip_radius + edge_margin;
    return edges->distance(p, lim + 1e-9, EdgeSide::Outside) <= lim;
}

bool CostField::inCorner(const Vec3& p, const Vec3& n, double tip_radius) const {
    if (!edges) return false;
    const double lim = tip_radius + edge_margin;
    return edges->distance(p, lim + 1e-9, EdgeSide::Inside, &n) <= lim;
}

bool inZone(const CosmeticSpec::Exclusion& z, const Vec3& p, const Vec3& n) {
    if (distance(p, z.center) > z.radius) return false;
    if (!z.face()) return true;
    const Vec3 zn = normalized(z.normal);
    return dot(normalized(n), zn) >= kZoneFaceCos && std::abs(dot(p - z.center, zn)) <= kZonePlane;
}

const CosmeticSpec::Exclusion* CostField::zoneOf(const Vec3& p, const Vec3& n) const {
    if (!cosmetic) return nullptr;
    for (const auto& e : cosmetic->exclusions)
        if (inZone(e, p, n)) return &e;
    return nullptr;
}

double CostField::cost(const Vec3& p, const Vec3& n, double tip_radius) const {
    // A corner beside an outside edge too is a narrow place (a ledge between a wall and its rim): no preference
    // there, or tips crowd onto ledges they barely fit.
    const bool edge = nearEdge(p, tip_radius), corner = !edge && inCorner(p, n, tip_radius);
    double c = corner ? corner_factor : 1.0;
    if (isCosmetic(p, n) && !corner) c += cosmetic_weight;
    if (edge) c += edge_weight;
    return c;
}

}  // namespace fruit
