// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>

#include "ProcessTemp.h"
#include "mesh/AabbTree.h"
#include "mesh/MeshAnalysis.h"
#include "mesh/Placement.h"
#include "mesh/Primitives.h"
#include "mesh/StlIO.h"
#include "support/SupportGeometry.h"

using namespace fruit;
using Catch::Approx;

static double ngonArea(double r, int n) { return 0.5 * n * r * r * std::sin(2 * kPi / n); }

TEST_CASE("primitives are closed, outward and have the right volume", "[mesh]") {
    const TriangleMesh box = makeBox({0, 0, 0}, {2, 3, 4});
    CHECK(box.isClosedManifold());
    CHECK(box.volume() == Approx(24));

    const int n = 64;
    const TriangleMesh cyl = makeCylinder({0, 0, 0}, 2, 5, n);
    CHECK(cyl.isClosedManifold());
    CHECK(cyl.volume() == Approx(ngonArea(2, n) * 5));

    const TriangleMesh cone = makeCone({0, 0, 0}, 1, {0, 0, 3}, n);
    CHECK(cone.isClosedManifold());
    CHECK(cone.volume() == Approx(ngonArea(1, n) * 3 / 3));

    // Slanted frustum keeps outward orientation.
    TriangleMesh fr;
    appendFrustum(fr, {0, 0, 0}, 1, {1, 2, 3}, 0.5, 32);
    CHECK(fr.isClosedManifold());
    CHECK(fr.volume() > 0);

    const TriangleMesh sph = makeSphere({1, 1, 1}, 2, 96);
    CHECK(sph.isClosedManifold());
    CHECK(sph.volume() == Approx(4.0 / 3.0 * kPi * 8).epsilon(0.01));
}

TEST_CASE("segmentsFor honours chord error", "[mesh]") {
    // 0.2 mm tip at 7 µm chord error needs ~9 segments; a 1 mm shaft ~19.
    CHECK(segmentsFor(0.1, 0.007) >= 9);
    CHECK(segmentsFor(0.1, 0.007) <= 13);
    const int n = segmentsFor(0.5, 0.007);
    CHECK(0.5 * (1 - std::cos(kPi / n)) <= 0.007);
}

TEST_CASE("STL round trip preserves geometry and welds vertices", "[mesh][io]") {
    const auto dir = testfiles::temp() / "fruit_test_stl";
    std::filesystem::create_directories(dir);
    const auto path = (dir / "cyl.stl").string();
    const TriangleMesh cyl = makeCylinder({1, 2, 3}, 2, 5, 48);
    writeStl(path, cyl);
    const TriangleMesh back = readStl(path);
    CHECK(back.faceCount() == cyl.faceCount());
    CHECK(back.vertexCount() == cyl.vertexCount());
    CHECK(back.isClosedManifold());
    CHECK(back.volume() == Approx(cyl.volume()).epsilon(1e-5));

    const auto ascii = (dir / "tri.stl").string();
    std::ofstream(ascii) << "solid t\nfacet normal 0 0 1\nouter loop\nvertex 0 0 0\nvertex 1 0 0\n"
                            "vertex 0 1 0\nendloop\nendfacet\nendsolid t\n";
    const TriangleMesh tri = readStl(ascii);
    CHECK(tri.faceCount() == 1);
    CHECK(tri.vertexCount() == 3);
}

TEST_CASE("inside-out shells are flipped; mirroring keeps orientation", "[mesh]") {
    TriangleMesh m = makeBox({0, 0, 0}, {1, 1, 1});
    for (auto& f : m.faces) std::swap(f[1], f[2]);
    CHECK(m.volume() < 0);
    m.append(makeBox({5, 0, 0}, {6, 1, 1}));
    CHECK(m.orientShellsOutward() == 1);
    CHECK(m.volume() == Approx(2));

    // A hollowed model: the inner, inverted shell is a cavity and must stay.
    TriangleMesh hollow = makeBox({0, 0, 0}, {10, 10, 10});
    TriangleMesh cavity = makeBox({2, 2, 2}, {8, 8, 8});
    for (auto& f : cavity.faces) std::swap(f[1], f[2]);
    hollow.append(cavity);
    int cavities = 0;
    CHECK(hollow.orientShellsOutward(&cavities) == 0);
    CHECK(cavities == 1);
    CHECK(hollow.volume() == Approx(1000 - 216));

    TriangleMesh b = makeBox({0, 0, 0}, {1, 2, 3});
    Transform mirror;
    mirror.m[0][0] = -1;
    b.transform(mirror);
    CHECK(b.volume() == Approx(6));
}

TEST_CASE("AABB ray casts and closest points", "[mesh]") {
    const TriangleMesh box = makeBox({0, 0, 0}, {10, 10, 10});
    const AabbTree tree(box);
    auto hit = tree.raycast({5, 5, -5}, {0, 0, 1});
    REQUIRE(hit);
    CHECK(hit->t == Approx(5));
    CHECK(hit->point.z == Approx(0).margin(1e-12));
    CHECK_FALSE(tree.raycast({20, 5, -5}, {0, 0, 1}));
    CHECK(tree.anyHit({5, 5, 5}, {1, 0, 0}, 10));
    CHECK_FALSE(tree.anyHit({5, 5, 5}, {1, 0, 0}, 4));
    const ClosestPoint cp = tree.closest({5, 5, 12});
    CHECK(cp.distance == Approx(2));
    CHECK(localThickness(tree, {5, 5, 0}, {0, 0, -1}) == Approx(10).epsilon(1e-6));
}

namespace {

// The first hit by testing every face (Moller-Trumbore), as raycast should find.
double bruteRay(const TriangleMesh& m, const Vec3& o, const Vec3& d, double t_max, double t_min, int32_t& face) {
    double best = t_max;
    face = -1;
    for (size_t i = 0; i < m.faces.size(); ++i) {
        const Vec3 &a = m.vertices[m.faces[i][0]], &b = m.vertices[m.faces[i][1]], &c = m.vertices[m.faces[i][2]];
        const Vec3 e1 = b - a, e2 = c - a, p = cross(d, e2);
        const double det = dot(e1, p);
        if (std::abs(det) < 1e-14) continue;
        const Vec3 q0 = o - a;
        const double u = dot(q0, p) / det;
        if (u < 0 || u > 1) continue;
        const Vec3 q = cross(q0, e1);
        const double v = dot(d, q) / det;
        if (v < 0 || u + v > 1) continue;
        const double t = dot(e2, q) / det;
        if (t > t_min && t <= best) {
            best = t;
            face = static_cast<int32_t>(i);
        }
    }
    return face >= 0 ? best : -1;
}

TriangleMesh rayTestMesh() {
    TriangleMesh m = makeSphere({0, 0, 5}, 4, 48);
    m.append(makeBox({6, -2, 0}, {9, 2, 12}));
    m.append(makeCylinder({-8, 0, 0}, 1.5, 10, 40));
    return m;
}

}  // namespace

TEST_CASE("AABB: raycast and anyHit agree with testing every face", "[mesh]") {
    const TriangleMesh m = rayTestMesh();
    const AabbTree tree(m);
    std::mt19937 rng(11);
    std::uniform_real_distribution<double> pos(-14, 14), dir(-1, 1), len(0.5, 30);
    int hits = 0, misses = 0;
    for (int i = 0; i < 3000; ++i) {
        const Vec3 o{pos(rng), pos(rng) * 0.5, pos(rng) * 0.7 + 5};
        Vec3 d{dir(rng), dir(rng), dir(rng)};
        if (norm(d) < 0.1) continue;
        d = d * (3.0 / norm(d));  // not a unit vector: both normalise it
        const Vec3 u = d / norm(d);
        const double t_max = i % 3 == 0 ? 1e9 : len(rng), t_min = i % 5 == 0 ? 0.5 : 1e-9;
        int32_t face;
        const double want = bruteRay(m, o, u, t_max, t_min, face);
        const auto got = tree.raycast(o, d, t_max, t_min);
        REQUIRE(got.has_value() == (face >= 0));
        CHECK(tree.anyHit(o, d, t_max, t_min) == (face >= 0));
        if (face >= 0) {
            ++hits;
            CHECK(got->t == Approx(want).epsilon(1e-9));
            CHECK(got->face == face);
            CHECK(got->point.x == Approx(o.x + u.x * want).margin(1e-8));
        } else {
            ++misses;
        }
    }
    CHECK(hits > 500);
    CHECK(misses > 500);
}

TEST_CASE("AABB: ray timing", "[.][perf]") {
    TriangleMesh m = makeSphere({0, 0, 5}, 4, 200);
    m.append(rayTestMesh());
    const AabbTree tree(m);
    std::mt19937 rng(5);
    std::uniform_real_distribution<double> pos(-10, 10), dir(-1, 1);
    std::vector<std::pair<Vec3, Vec3>> rays;
    for (int i = 0; i < 400000; ++i) {
        Vec3 d{dir(rng), dir(rng), dir(rng)};
        if (norm(d) < 0.1) { --i; continue; }
        rays.push_back({{pos(rng), pos(rng), pos(rng) + 5}, d});
    }
    double best_r = 1e9, best_a = 1e9;
    size_t sink = 0;
    for (int rep = 0; rep < 3; ++rep) {
        auto t0 = std::chrono::steady_clock::now();
        for (const auto& [o, d] : rays) sink += tree.raycast(o, d, 100).has_value();
        auto t1 = std::chrono::steady_clock::now();
        for (const auto& [o, d] : rays) sink += tree.anyHit(o, d, 100);
        auto t2 = std::chrono::steady_clock::now();
        best_r = std::min(best_r, std::chrono::duration<double>(t1 - t0).count());
        best_a = std::min(best_a, std::chrono::duration<double>(t2 - t1).count());
    }
    std::printf("400000 rays: raycast %.3f s, anyHit %.3f s (best of 3; hits %zu)\n", best_r, best_a, sink);
}

TEST_CASE("AABB: nearerThan and distanceBelow answer as closest() does", "[mesh]") {
    TriangleMesh m = makeSphere({0, 0, 5}, 4, 48);
    m.append(makeBox({6, -2, 0}, {9, 2, 12}));
    m.append(makeCylinder({-8, 0, 0}, 1.5, 10, 40));
    const AabbTree tree(m);
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> x(-14, 14), z(-4, 16), lim(0, 6);
    int near = 0, far = 0;
    for (int i = 0; i < 4000; ++i) {
        const Vec3 p{x(rng), x(rng) * 0.5, z(rng)};
        const double d = tree.closest(p).distance;
        // At random limits, and at the distance itself and either side of it.
        for (const double L : {lim(rng), d, std::nextafter(d, 1e9), std::nextafter(d, -1e9), 0.0}) {
            const bool n = tree.nearerThan(p, L);
            CHECK(n == (d < L));
            near += n;
            far += !n;
            const double below = tree.distanceBelow(p, L);
            if (d < L) CHECK(below == d);
            else CHECK(below >= L);
        }
    }
    CHECK(near > 1000);
    CHECK(far > 1000);
}

TEST_CASE("minima come from the mesh: cone apex, sphere pole, box plateau", "[mesh][analysis]") {
    // Downward cone: apex at z = 0.
    const TriangleMesh cone = makeCone({0, 0, 5}, 2, {1, 1, 0}, 32);
    auto minima = findMinima(cone);
    REQUIRE(minima.size() == 1);
    CHECK(minima[0].point.z == Approx(0));
    CHECK(minima[0].point.x == Approx(1));

    const TriangleMesh sph = makeSphere({0, 0, 3}, 1, 32);
    minima = findMinima(sph);
    REQUIRE(minima.size() == 1);
    CHECK(minima[0].z == Approx(2));

    // Box bottom face is one plateau minimum at its centre.
    const TriangleMesh box = makeBox({0, 0, 1}, {4, 2, 3});
    minima = findMinima(box);
    REQUIRE(minima.size() == 1);
    CHECK(minima[0].point.x == Approx(2));
    CHECK(minima[0].point.y == Approx(1));
    CHECK(minima[0].vertices.size() == 4);

    // Two separate boxes at different heights: two minima, lowest first.
    TriangleMesh two = makeBox({0, 0, 2}, {1, 1, 3});
    two.append(makeBox({5, 0, 1}, {6, 1, 2}));
    minima = findMinima(two);
    REQUIRE(minima.size() == 2);
    CHECK(minima[0].z == Approx(1));
}

TEST_CASE("placement centres the model and sets elevation", "[mesh]") {
    TriangleMesh box = makeBox({10, 20, 30}, {12, 26, 31});
    placeOnPlate(box, {0, 0, 0}, 5.0);
    const BBox3 b = box.bbox();
    CHECK(b.min.z == Approx(5));
    CHECK(b.center().x == Approx(0).margin(1e-12));
    CHECK(b.center().y == Approx(0).margin(1e-12));
}

TEST_CASE("pinhead geometry penetrates the part by the spec'd depth", "[support]") {
    TriangleMesh m;
    PinheadSpec s;
    s.tip_diameter = 0.4;
    s.penetration = 0.15;
    const Vec3 j = appendPinhead(m, {0, 0, 5}, {0, 0, -1}, s);
    const BBox3 b = m.bbox();
    CHECK(b.max.z == Approx(5.15));
    CHECK(j.z == Approx(5 - (0.2 - 0.15) - (0.2 + 1.0 + 0.5)));
    // Each primitive is a closed outward shell.
    int shells = 0;
    m.shellIds(&shells);
    CHECK(shells == 3);
    CHECK(m.volume() > 0);
}
