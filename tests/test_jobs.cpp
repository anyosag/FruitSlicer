// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
// Progress, cancellation, worker-thread exceptions and checked file output:
// what a GUI needs to run engine work on a background thread.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#if defined(__APPLE__)
#include <sys/xattr.h>

#include <cstdlib>
#include <cstring>
#endif

#include "ProcessTemp.h"
#include "core/JobControl.h"
#include "core/OutFile.h"
#include "core/Parallel.h"
#include "formats/GooExport.h"
#include "io/PngWriter.h"
#include "layers/LayerStack.h"
#include "mesh/Placement.h"
#include "mesh/Primitives.h"
#include "mesh/StlIO.h"
#include "printer/PrinterProfile.h"
#include "stability/Stability.h"
#include "support/OrientationSearch.h"
#include "support/PointGenerator.h"
#include "support/SupportTree.h"
#include "support/SupportValidator.h"

using namespace fruit;
using Catch::Approx;

namespace {

std::filesystem::path tmpDir() {
    const auto dir = testfiles::temp() / "fruit_test_jobs";
    std::filesystem::create_directories(dir);
    return dir;
}

// Records every report; never-decreasing is checked by the tests.
struct Recorder {
    std::mutex mu;
    std::vector<std::pair<std::string, double>> seen;
    JobControl::Sink sink() {
        return [this](std::string_view stage, double f) {
            std::lock_guard<std::mutex> lock(mu);
            seen.emplace_back(std::string(stage), f);
        };
    }
    bool monotonic() {
        for (size_t i = 1; i < seen.size(); ++i)
            if (seen[i].second < seen[i - 1].second) return false;
        return true;
    }
    std::set<std::string> stages() {
        std::set<std::string> s;
        for (const auto& [k, v] : seen) s.insert(k);
        return s;
    }
};

TriangleMesh testModel() {
    // A box with an overhanging shelf: islands, overhangs and some layers.
    TriangleMesh m = makeBox({-4, -4, 0}, {4, 4, 6});
    m.append(makeBox({-4, 4, 4}, {4, 10, 6}));
    placeOnPlate(m, {0, 0, 0}, 5.0);
    return m;
}

}  // namespace

TEST_CASE("job control: sub-ranges map into the parent and never go backwards", "[jobs]") {
    Recorder rec;
    JobControl ctl(rec.sink());
    ctl.report("a", 0.5);
    const JobControl half = ctl.sub(0.5, 1.0);
    half.report("b", 0.0);  // maps to 0.5
    half.report("b", 0.5);  // 0.75
    ctl.report("a", 0.2);   // older stage reporting less: clamped
    half.sub(0.5, 1.0).report("c", 1.0);
    REQUIRE(rec.seen.size() == 5);
    CHECK(rec.seen[1].second == Approx(0.5));
    CHECK(rec.seen[2].second == Approx(0.75));
    CHECK(rec.seen[3].second == Approx(0.75));
    CHECK(rec.seen[4].second == Approx(1.0));
    CHECK(rec.monotonic());
}

TEST_CASE("job control: cancel is shared by children; none() is inert", "[jobs]") {
    JobControl ctl;
    const JobControl child = ctl.sub(0.2, 0.4);
    const JobControl quiet = ctl.silent();
    CHECK_NOTHROW(child.check());
    // Code that polls an atomic sees the same flag through every child.
    const std::atomic<bool>* flag = child.cancelFlag();
    REQUIRE(flag != nullptr);
    CHECK(flag == quiet.cancelFlag());
    CHECK_FALSE(flag->load());
    CHECK(JobControl::none().cancelFlag() == nullptr);
    ctl.cancel();
    CHECK(flag->load());
    CHECK(child.cancelled());
    CHECK(quiet.cancelled());
    CHECK_THROWS_AS(child.check(), Cancelled);
    CHECK_THROWS_AS(quiet.step("x", 0.5), Cancelled);
    JobControl::none().cancel();
    CHECK_FALSE(JobControl::none().cancelled());
    CHECK_NOTHROW(JobControl::none().check());
}

TEST_CASE("job control: work side by side fills the bar together, not at the pace of the furthest", "[jobs]") {
    Recorder rec;
    JobControl ctl(rec.sink());
    const std::vector<JobControl> each = ctl.sub(0.5, 1.0, "outer").shares(4);
    REQUIRE(each.size() == 4);
    // One piece done: a quarter of the stretch, where a sub() of its own would have filled it.
    each[3].report("x", 1.0);
    CHECK(rec.seen.back().second == Approx(0.5 + 0.5 * 0.25));
    CHECK(rec.seen.back().first == "outer|x");
    // A piece's own children and labels, inside its share.
    each[0].sub(0.0, 0.5, "inner").report("y", 1.0);
    CHECK(rec.seen.back().first == "outer|inner|y");
    each[1].report("x", 0.5);
    each[2].report("x", 0.5);
    CHECK(rec.seen.back().second == Approx(0.5 + 0.5 * (0.25 + 3 * 0.125)));
    // A piece never goes back; all of them done is the end of the stretch.
    each[1].report("x", 0.1);
    CHECK(rec.seen.back().second == Approx(0.5 + 0.5 * (0.25 + 3 * 0.125)));
    for (const JobControl& c : each) c.report("x", 1.0);
    CHECK(rec.seen.back().second == Approx(1.0));
    CHECK(rec.monotonic());

    // Weighted: each piece counts by its weight; one with none counts for nothing; pieces of a piece.
    Recorder w;
    JobControl wc(w.sink());
    const std::vector<JobControl> parts = wc.shares({3.0, 1.0, 0.0});
    parts[1].report("b", 1.0);
    CHECK(w.seen.back().second == Approx(0.25));
    parts[2].report("c", 1.0);
    CHECK(w.seen.back().second == Approx(0.25));
    const std::vector<JobControl> halves = parts[0].shares(2);
    halves[0].report("a", 1.0);
    CHECK(w.seen.back().second == Approx(0.25 + 0.75 * 0.5));
    // No weights to go by: equal pieces.
    Recorder z;
    JobControl(z.sink()).shares({0.0, 0.0})[0].report("z", 1.0);
    CHECK(z.seen.back().second == Approx(0.5));

    // The cancel flag is the parent's; silent pieces and none()'s report nothing.
    wc.cancel();
    CHECK_THROWS_AS(halves[1].check(), Cancelled);
    const std::size_t before = rec.seen.size();
    ctl.silent().shares(2)[0].report("q", 1.0);
    JobControl::none().shares(2)[1].report("q", 1.0);
    CHECK(rec.seen.size() == before);
    CHECK_FALSE(JobControl::none().shares(1)[0].cancelled());

    // From many threads at once: never backwards, and the end when all are done.
    Recorder many;
    const std::vector<JobControl> threads = JobControl(many.sink()).shares(8);
    parallelFor(8, 8, [&](std::size_t i) {
        for (int k = 1; k <= 50; ++k) threads[i].report("t", k / 50.0);
    });
    CHECK(many.monotonic());
    CHECK(many.seen.back().second == Approx(1.0));
}

TEST_CASE("worker threads: the first exception reaches the caller, nothing terminates", "[jobs]") {
    std::atomic<int> started{0};
    CHECK_THROWS_WITH(runThreads(6,
                                 [&](unsigned t, const std::atomic<bool>&) {
                                     ++started;
                                     if (t == 3) throw std::runtime_error("worker 3 failed");
                                 }),
                      Catch::Matchers::Equals("worker 3 failed"));
    CHECK(started == 6);

    std::vector<std::atomic<int>> hits(500);
    parallelFor(hits.size(), 4, [&](size_t i) { ++hits[i]; });
    for (const auto& h : hits) CHECK(h == 1);
    CHECK_THROWS_AS(parallelFor(100, 4, [&](size_t i) {
                        if (i == 40) throw std::out_of_range("index 40");
                    }),
                    std::out_of_range);
}

TEST_CASE("threads: 0 means the default, all cores unless set lower", "[jobs]") {
    const unsigned all = resolveThreads(0);
    CHECK(all >= 1);
    CHECK(resolveThreads(3) == 3);  // an explicit count is kept
    setDefaultThreads(1);
    CHECK(resolveThreads(0) == 1);
    CHECK(resolveThreads(5) == 5);
    setDefaultThreads(all + 100);  // never more than there are cores
    CHECK(resolveThreads(0) == all);
    setDefaultThreads(0);
    CHECK(resolveThreads(0) == all);
}

TEST_CASE("slicing: progress reaches 1; a failing progress sink and cancel both surface", "[jobs]") {
    const TriangleMesh m = testModel();
    Recorder rec;
    const LayerStack ok = sliceModel(m, 0.05, nullptr, 4, JobControl(rec.sink()));
    CHECK(ok.size() > 100);
    REQUIRE_FALSE(rec.seen.empty());
    CHECK(rec.seen.back().second == Approx(1.0));
    CHECK(rec.monotonic());
    CHECK(rec.stages() == std::set<std::string>{"slice"});

    // An exception thrown on a slicing worker thread is rethrown here.
    std::atomic<int> calls{0};
    JobControl throwing([&](std::string_view, double) {
        if (++calls == 40) throw std::runtime_error("sink failed");
    });
    CHECK_THROWS_WITH(sliceModel(m, 0.05, nullptr, 4, throwing), Catch::Matchers::Equals("sink failed"));

    // A control whose own sink cancels it halfway, as a Cancel button would.
    std::shared_ptr<JobControl> holder = std::make_shared<JobControl>();
    *holder = JobControl([holder_weak = std::weak_ptr<JobControl>(holder)](std::string_view, double f) {
        if (f > 0.5)
            if (auto h = holder_weak.lock()) h->cancel();
    });
    CHECK_THROWS_AS(sliceModel(m, 0.05, nullptr, 4, *holder), Cancelled);
}

TEST_CASE("point generation: stages, cancellation and returned layer analysis", "[jobs]") {
    const TriangleMesh m = testModel();
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    Recorder rec;
    const PointGenResult res = generateSupportPoints(m, cfg, {}, JobControl(rec.sink()));
    CHECK(rec.monotonic());
    CHECK(rec.seen.back().second == Approx(1.0));
    const auto st = rec.stages();
    CHECK(st.count("slice"));
    CHECK(st.count("islands"));
    CHECK(st.count("points"));
    // The analysis is what the points came from.
    REQUIRE(res.analysis.layers);
    REQUIRE(res.analysis.islands);
    REQUIRE(res.analysis.hollows);
    CHECK(res.analysis.layers->size() == res.stats.layers);
    CHECK(res.analysis.islands->parts().size() == res.stats.parts);
    CHECK(res.analysis.islands->islands().size() == res.stats.islands);

    // Precomputed layers give the very same points.
    PointGenOptions reuse;
    reuse.layers = res.analysis.layers;
    const PointGenResult again = generateSupportPoints(m, cfg, reuse);
    REQUIRE(again.points.size() == res.points.size());
    for (size_t i = 0; i < res.points.size(); ++i) {
        CHECK(again.points[i].id == res.points[i].id);
        CHECK(again.points[i].pos.z == res.points[i].pos.z);
    }
    SupportConfig other = cfg;
    other.layer_height = 0.05;
    CHECK_THROWS_AS(generateSupportPoints(m, other, reuse), std::invalid_argument);

    // Cancelled while placing points.
    auto holder = std::make_shared<JobControl>();
    *holder = JobControl([w = std::weak_ptr<JobControl>(holder)](std::string_view stage, double) {
        if (stage == "points")
            if (auto h = w.lock()) h->cancel();
    });
    CHECK_THROWS_AS(generateSupportPoints(m, cfg, {}, *holder), Cancelled);
}

TEST_CASE("point generation: every step moves the bar, none takes it to the end early", "[jobs]") {
    // The islands, a few hundredths of the time, used to report the whole of the planner's stretch: placing the tips
    // layer by layer, pruning and each tip's own load (nearly all the time on large models) never moved the bar.
    const TriangleMesh m = testModel();
    SupportConfig cfg;
    cfg.layer_height = 0.05;
    for (const bool relieve : {false, true}) {
        CAPTURE(relieve);
        Recorder rec;
        PointGenOptions o;
        o.relieve = relieve;
        generateSupportPoints(m, cfg, o, JobControl(rec.sink()));
        CHECK(rec.monotonic());
        CHECK(rec.seen.back().second == Approx(1.0));
        std::set<double> placing;
        for (const auto& [stage, f] : rec.seen)
            if (stage == "points") placing.insert(f);
        REQUIRE_FALSE(placing.empty());
        CHECK(*placing.begin() < 0.1);  // the layers start near the start of the bar...
        CHECK(placing.size() >= 8);     // ...and move it as they go
    }
}

TEST_CASE("print replay: every step moves the bar, none takes it to the end early", "[jobs]") {
    // Building the parts used to report the whole of the replay's stretch: the pulls, the pull layer by layer and
    // the replays (nearly all the time) never moved the bar. A 6 mm slab held 2 mm up by one support under its
    // middle: the support's joint to it is what the replays break.
    const auto square = [](double half) {
        return Path{toPoint({-half, -half}), toPoint({half, -half}), toPoint({half, half}), toPoint({-half, half})};
    };
    LayerStack print, model;
    for (LayerStack* s : {&print, &model}) {
        s->layer_height = 0.05;
        s->slices.resize(80);
        for (int L = 0; L < 80; ++L) s->sample_z.push_back((L + 0.5) * 0.05);
    }
    for (int L = 0; L < 40; ++L) print.slices[static_cast<size_t>(L)] = {square(0.5)};
    for (int L = 40; L < 80; ++L) print.slices[static_cast<size_t>(L)] = model.slices[static_cast<size_t>(L)] = {square(3)};
    StabilityInput in;
    in.print = &print;
    in.model = &model;
    in.tips.push_back({{0, 0, 2.0}, 1.0});
    Recorder rec;
    analyzeStability(in, StabilityConfig{}, JobControl(rec.sink()));
    CHECK(rec.monotonic());
    std::map<std::string, double> first;
    std::set<double> replays;
    for (const auto& [stage, f] : rec.seen) {
        first.emplace(stage, f);
        if (stage == "replays") replays.insert(f);
    }
    REQUIRE(first.count("stress"));
    REQUIRE(first.count("replays"));
    CHECK(first.at("stress") < 0.8);
    CHECK(first.at("replays") < 0.99);
    CHECK(replays.size() >= 3);
}

TEST_CASE("orientation search: same results on 1 or many threads; finalists keep their points", "[jobs]") {
    TriangleMesh t = makeBox({-1, -1, 0}, {1, 1, 8});
    t.append(makeBox({-8, -4, 8}, {8, 4, 9}));
    OrientOptions o;
    o.directions = 16;
    o.finalists = 3;
    o.cfg.layer_height = 0.1;
    o.threads = 1;
    const auto one = searchOrientations(t, o);
    o.threads = 4;
    Recorder rec;
    const auto many = searchOrientations(t, o, JobControl(rec.sink()));
    REQUIRE(one.size() == many.size());
    for (size_t i = 0; i < one.size(); ++i) {
        CHECK(one[i].evaluated == many[i].evaluated);
        CHECK(one[i].points == many[i].points);
        CHECK(one[i].score == many[i].score);
        CHECK(one[i].proxy == many[i].proxy);
        CHECK(one[i].euler_deg.x == many[i].euler_deg.x);
    }
    CHECK(rec.monotonic());
    CHECK(rec.stages() == std::set<std::string>{"orient.score", "orient.evaluate"});
    // The kept points are the generator's points for that orientation.
    const OrientationResult& best = many.front();
    REQUIRE(best.evaluated);
    CHECK(best.support_points.size() == best.points);
    TriangleMesh m = t;
    m.transform(best.rotation);
    placeOnPlate(m, {0, 0, 0}, o.elevation);
    const auto fresh = generateSupportPoints(m, o.cfg);
    REQUIRE(fresh.points.size() == best.support_points.size());
    for (size_t i = 0; i < fresh.points.size(); ++i) CHECK(fresh.points[i].id == best.support_points[i].id);

    JobControl cancelled;
    cancelled.cancel();
    CHECK_THROWS_AS(searchOrientations(t, o, cancelled), Cancelled);
}

TEST_CASE("support tree and validation report progress and can be cancelled", "[jobs]") {
    const TriangleMesh m = testModel();
    SupportConfig cfg;
    cfg.layer_height = 0.1;
    const auto pts = generateSupportPoints(m, cfg).points;
    REQUIRE_FALSE(pts.empty());
    TreeConfig tc;
    Recorder rec;
    const SupportTree tree = buildSupportTree(m, pts, tc, 0.4, JobControl(rec.sink()));
    CHECK(rec.monotonic());
    CHECK(rec.seen.back().second == Approx(1.0));
    CHECK(rec.stages() == std::set<std::string>{"tree"});
    JobControl stop;
    stop.cancel();
    CHECK_THROWS_AS(buildSupportTree(m, pts, tc, 0.4, stop), Cancelled);
    CHECK_THROWS_AS(validateSupported(m, tree.mesh(tc), 0.1, cfg.link_grow, 0.12, 2.7e-4, stop), Cancelled);
}

TEST_CASE(".goo export: cancelled or failed exports leave no file and keep an older one", "[jobs]") {
    const TriangleMesh cube = makeBox({-5, -5, 0}, {5, 5, 2});
    GooHeader h;
    h.layer_height = 0.05f;
    h.print.exposure = 2.5f;
    h.print.bottom_exposure = 25.0f;
    const RasterGrid grid = RasterGrid::fromPrinter(PrinterProfile::saturn4Ultra16k());
    const auto path = (tmpDir() / "cancel.goo").string();
    std::filesystem::remove(path);
    Recorder rec;
    const GooExportResult ok = exportGoo(cube, h, grid, {}, path, JobControl(rec.sink()));
    CHECK(ok.layers == 40);
    CHECK(std::filesystem::exists(path));
    CHECK_FALSE(std::filesystem::exists(path + ".part"));
    CHECK(rec.stages() == std::set<std::string>{"slice", "rasterize"});
    CHECK(rec.monotonic());
    const auto size_before = std::filesystem::file_size(path);

    auto holder = std::make_shared<JobControl>();
    *holder = JobControl([w = std::weak_ptr<JobControl>(holder)](std::string_view stage, double) {
        if (stage == "rasterize")
            if (auto c = w.lock()) c->cancel();
    });
    CHECK_THROWS_AS(exportGoo(cube, h, grid, {}, path, *holder), Cancelled);
    CHECK(std::filesystem::file_size(path) == size_before);  // the older file is untouched
    CHECK_FALSE(std::filesystem::exists(path + ".part"));

    // Layers sliced at another height are refused.
    const LayerStack wrong = sliceModel(cube, 0.1);
    CHECK_THROWS_AS(exportGooLayers(wrong, &cube, h, grid, {}, path), std::invalid_argument);
}

TEST_CASE("checked output: unfinished atomic files vanish; write errors throw", "[jobs]") {
    const auto path = (tmpDir() / "atomic.bin").string();
    std::filesystem::remove(path);
    {
        OutFile f(path, true);
        f.write("abc", 3);
    }  // never committed
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK_FALSE(std::filesystem::exists(path + ".part"));
    {
        OutFile f(path, true);
        f.write("abcdef", 6);
        f.commit();
    }
    CHECK(std::filesystem::file_size(path) == 6);
    // An STL writer abandoned midway (an exception) leaves nothing behind.
    const auto stl = (tmpDir() / "abandoned.stl").string();
    std::filesystem::remove(stl);
    try {
        StlWriter w(stl);
        w.add(makeBox({0, 0, 0}, {1, 1, 1}));
        throw std::runtime_error("interrupted");
    } catch (const std::runtime_error&) {
    }
    CHECK_FALSE(std::filesystem::exists(stl));
    CHECK_THROWS(OutFile((tmpDir() / "no_such_dir" / "x.bin").string()));
#if defined(__linux__)
    // /dev/full fails every write with ENOSPC: the error must surface.
    if (std::filesystem::exists("/dev/full")) {
        CHECK_THROWS([] {
            OutFile f("/dev/full");
            std::vector<char> big(1 << 20, 'x');
            f.write(big.data(), big.size());
            f.commit();
        }());
    }
#endif
}

namespace {

void put(const std::string& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << text;
}

std::string got(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// The names in a folder, sorted.
std::set<std::string> names(const std::filesystem::path& dir) {
    std::set<std::string> out;
    for (const auto& e : std::filesystem::directory_iterator(dir)) out.insert(e.path().filename().string());
    return out;
}

// A fresh, empty folder of this test's own.
std::filesystem::path emptyDir(const char* name) {
    const auto dir = tmpDir() / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

// A file system whose renames succeed except where `refuse` says (then with
// `why`); `seen` lists every rename asked for, as "from>to" file names.
struct Renames {
    std::function<bool(const std::string& from, const std::string& to)> refuse;
    std::error_code why = std::make_error_code(std::errc::permission_denied);
    std::vector<std::string> seen;
    RenameFn fn() {
        return [this](const std::string& from, const std::string& to) {
            seen.push_back(std::filesystem::path(from).filename().string() + ">" +
                           std::filesystem::path(to).filename().string());
            if (refuse && refuse(from, to)) return why;
            return renameFile(from, to);
        };
    }
};

bool endsWith(const std::string& s, const std::string& end) {
    return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
}

}  // namespace

TEST_CASE("replacing a file: the new one takes the old one's name, with nothing left beside it", "[jobs]") {
    const auto dir = emptyDir("replace_plain");
    const std::string to = (dir / "print.goo").string(), from = partPath(to);
    CHECK(endsWith(from, "print.goo.part"));
    put(from, "first");
    replaceFile(from, to);  // nothing there yet
    CHECK(got(to) == "first");
    put(from, "second");
    replaceFile(from, to);  // over the first
    CHECK(got(to) == "second");
    CHECK(names(dir) == std::set<std::string>{"print.goo"});
    // An atomic OutFile is put in place the same way.
    {
        OutFile f(to, true);
        f.write("third", 5);
        f.commit();
    }
    CHECK(got(to) == "third");
    CHECK(names(dir) == std::set<std::string>{"print.goo"});
}

TEST_CASE("replacing a file where renaming over it is refused: the old one goes aside, then away", "[jobs]") {
    // FAT32 and exFAT drivers may refuse to rename over a file, and Windows
    // does while another program has it open.
    const auto dir = emptyDir("replace_aside");
    const std::string to = (dir / "print.goo").string(), from = partPath(to);
    put(to, "old");
    put(from, "new");
    Renames r;
    r.refuse = [](const std::string&, const std::string& t) { return std::filesystem::exists(t); };
    replaceFile(from, to, r.fn());
    CHECK(got(to) == "new");
    CHECK(names(dir) == std::set<std::string>{"print.goo"});  // the old one was deleted once the new one was in
    CHECK(r.seen == std::vector<std::string>{"print.goo.part>print.goo", "print.goo>print.goo.old",
                                             "print.goo.part>print.goo"});
    // A file of yours called print.goo.old is left alone: the old one waits under another name.
    put(to, "old");
    put(from, "newer");
    put(to + ".old", "yours");
    r.seen.clear();
    replaceFile(from, to, r.fn());
    CHECK(got(to) == "newer");
    CHECK(got(to + ".old") == "yours");
    CHECK(names(dir) == std::set<std::string>{"print.goo", "print.goo.old"});
    CHECK(r.seen[1] == "print.goo>print.goo.old2");
}

TEST_CASE("a file that can't be replaced is kept as it was, and the error says why", "[jobs]") {
    const auto dir = emptyDir("replace_refused");
    const std::string to = (dir / "print.goo").string(), from = partPath(to);
    const std::string denied = std::make_error_code(std::errc::permission_denied).message();
    auto again = [&] {
        put(to, "old");
        put(from, "new");
    };
    auto message = [&](const RenameFn& fn) {
        try {
            replaceFile(from, to, fn);
        } catch (const std::runtime_error& e) {
            return std::string(e.what());
        }
        return std::string("(no error)");
    };

    SECTION("every rename refused") {
        again();
        Renames r;
        r.refuse = [](const std::string&, const std::string&) { return true; };
        const std::string m = message(r.fn());
        CHECK_THAT(m, Catch::Matchers::ContainsSubstring("cannot replace " + to + ": " + denied));
        CHECK_THAT(m, !Catch::Matchers::ContainsSubstring("Undefined error"));  // the cleanup's own result, before
        CHECK(got(to) == "old");
        CHECK(names(dir) == std::set<std::string>{"print.goo"});  // the new one removed
    }
    SECTION("the new one refused its name once the old one was aside: the old one goes back") {
        again();
        Renames r;
        int from_to = 0;
        r.refuse = [&](const std::string& f, const std::string& t) {
            return f == from && t == to && ++from_to <= 2;  // over the old one, then into its empty place
        };
        r.why = std::make_error_code(std::errc::io_error);
        const std::string m = message(r.fn());
        CHECK_THAT(m, Catch::Matchers::ContainsSubstring(std::make_error_code(std::errc::io_error).message()));
        CHECK(got(to) == "old");
        CHECK(names(dir) == std::set<std::string>{"print.goo"});
        CHECK(r.seen.back() == "print.goo.old>print.goo");
    }
    SECTION("nor could the old one go back: both are kept, and the message says where") {
        again();
        Renames r;
        r.refuse = [&](const std::string& f, const std::string&) { return f != to; };  // only the old one moves
        const std::string m = message(r.fn());
        CHECK_THAT(m, Catch::Matchers::ContainsSubstring("the old file is kept as print.goo.old and the new one as "
                                                         "print.goo.part"));
        CHECK(got(to + ".old") == "old");
        CHECK(got(from) == "new");
        CHECK_FALSE(std::filesystem::exists(to));
    }
    SECTION("a driver that drops the old file and then fails: the new one is tried again") {
        again();
        Renames r;
        int calls = 0;
        const int failures = GENERATE(1, 2);
        r.refuse = [&](const std::string&, const std::string& t) {
            if (++calls == 1) std::filesystem::remove(t);
            return calls <= failures;
        };
        const std::string m = message(r.fn());
        if (failures == 1) {
            CHECK(m == "(no error)");
            CHECK(got(to) == "new");
        } else {  // still refused: the new one is never lost
            CHECK_THAT(m, Catch::Matchers::ContainsSubstring("the new file is kept as print.goo.part"));
            CHECK(got(from) == "new");
        }
    }
    SECTION("nothing there and the rename refused: no file is left") {
        std::filesystem::remove(to);
        put(from, "new");
        Renames r;
        r.refuse = [](const std::string&, const std::string&) { return true; };
        CHECK_THAT(message(r.fn()), Catch::Matchers::ContainsSubstring("cannot save " + to + ": " + denied));
        CHECK(names(dir).empty());
    }
    SECTION("a folder of that name is never replaced") {
        std::filesystem::remove(to);
        std::filesystem::create_directories(std::filesystem::path(to) / "inside");
        put(from, "new");
        CHECK_THAT(message(renameFile), Catch::Matchers::ContainsSubstring("a folder has that name"));
        CHECK(std::filesystem::is_directory(std::filesystem::path(to) / "inside"));
        CHECK_FALSE(std::filesystem::exists(from));
    }
    SECTION("on the real file system, a new file that has gone leaves the old one as it was") {
        put(to, "old");
        std::filesystem::remove(from);
        const std::string m = message(renameFile);
        CHECK_THAT(m, Catch::Matchers::StartsWith("cannot replace " + to + ": "));
        CHECK_THAT(m, !Catch::Matchers::ContainsSubstring("Undefined error"));
        CHECK(got(to) == "old");
        CHECK(names(dir) == std::set<std::string>{"print.goo"});
    }
}

#if defined(_WIN32)
namespace {

// Another program holding a file open as many do: others may read and
// write it, but not delete or rename it.
struct HeldOpen {
    HANDLE h;
    explicit HeldOpen(const std::string& path)
        : h(CreateFileW(std::filesystem::path(path).wstring().c_str(), GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    ~HeldOpen() { close(); }
    void close() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
};

}  // namespace

TEST_CASE("Windows: an old file held open for a moment is replaced once it is let go", "[jobs]") {
    // A virus scanner or Explorer's preview looking at the file on the drive.
    const auto dir = emptyDir("replace_held_briefly");
    const std::string to = (dir / "print.goo").string(), from = partPath(to);
    put(to, "old");
    put(from, "new");
    auto held = std::make_unique<HeldOpen>(to);
    REQUIRE(held->h != INVALID_HANDLE_VALUE);
    std::thread let_go([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        held->close();
    });
    replaceFile(from, to);
    let_go.join();
    CHECK(got(to) == "new");
    CHECK(names(dir) == std::set<std::string>{"print.goo"});
}

TEST_CASE("Windows: an old file another program keeps open is kept as it was", "[jobs]") {
    const auto dir = emptyDir("replace_held");
    const std::string to = (dir / "print.goo").string(), from = partPath(to);
    put(to, "old");
    put(from, "new");
    HeldOpen held(to);
    REQUIRE(held.h != INVALID_HANDLE_VALUE);
    CHECK_THROWS_WITH(replaceFile(from, to), Catch::Matchers::StartsWith("cannot replace " + to + ": "));
    held.close();
    CHECK(got(to) == "old");
    CHECK(names(dir) == std::set<std::string>{"print.goo"});
}

TEST_CASE("Windows: a read-only old file is replaced once you have said to", "[jobs]") {
    // Renaming over it is refused, but it can be moved aside and deleted.
    const auto dir = emptyDir("replace_read_only");
    const std::string to = (dir / "print.goo").string(), from = partPath(to);
    put(to, "old");
    put(from, "new");
    // Windows marks a file read-only once no one may write it.
    const auto writable = std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
                          std::filesystem::perms::others_write;
    std::filesystem::permissions(to, writable, std::filesystem::perm_options::remove);
    REQUIRE((GetFileAttributesW(std::filesystem::path(to).wstring().c_str()) & FILE_ATTRIBUTE_READONLY) != 0);
    replaceFile(from, to);
    CHECK(got(to) == "new");
    CHECK(names(dir) == std::set<std::string>{"print.goo"});
}
#endif

TEST_CASE("staged output: the finished file waits at .part, and an unfinished one vanishes", "[jobs]") {
    const auto dir = emptyDir("staged");
    const std::string path = (dir / "print.goo").string();
    put(path, "old");
    {
        OutFile f(path, OutFile::Mode::Staged);
        CHECK(f.writePath() == partPath(path));
        f.write("new", 3);
        f.commit();
    }
    CHECK(got(path) == "old");  // untouched until its caller puts the new one in place
    CHECK(got(partPath(path)) == "new");
    {
        OutFile f(path, OutFile::Mode::Staged);
        f.write("x", 1);
    }  // never committed
    CHECK_FALSE(std::filesystem::exists(partPath(path)));
    CHECK(got(path) == "old");
    // A staged .goo export leaves the old file alone too, and says how big the new one is.
    const TriangleMesh cube = makeBox({-5, -5, 0}, {5, 5, 2});
    GooHeader h;
    h.layer_height = 0.05f;
    h.print.exposure = 2.5f;
    h.print.bottom_exposure = 25.0f;
    GooExportOptions o;
    o.staged = true;
    const GooExportResult r =
        exportGoo(cube, h, RasterGrid::fromPrinter(PrinterProfile::saturn4Ultra16k()), o, path);
    CHECK(got(path) == "old");
    CHECK(r.bytes == std::filesystem::file_size(partPath(path)));
    CHECK(r.layers == 40);
}

TEST_CASE("checked output: a full drive is told apart from other write errors", "[jobs]") {
    // The Print step says what to do about a full drive; it needs to know.
    CHECK_THROWS_AS(OutFile((tmpDir() / "no_such_dir" / "x.bin").string()), std::system_error);
#if defined(__linux__)
    if (std::filesystem::exists("/dev/full")) {
        try {
            OutFile f("/dev/full");
            std::vector<char> big(1 << 20, 'x');
            f.write(big.data(), big.size());
            f.commit();
            FAIL("no error");
        } catch (const std::system_error& e) {
            CHECK(e.code() == std::errc::no_space_on_device);
            CHECK_THAT(std::string(e.what()), Catch::Matchers::StartsWith("cannot write /dev/full: "));
        }
    }
#endif
}

TEST_CASE("a file called ._<name> is left alone where the drive keeps attributes itself", "[jobs]") {
    // As here: APFS on macOS, and every drive on Windows and Linux. Only on
    // FAT32 and exFAT does macOS keep a file's attributes in one.
    const auto dir = emptyDir("dot_underscore_kept");
    const std::string path = (dir / "print.goo").string();
    put((dir / "._print.goo").string(), "yours");
    put((dir / "._print.goo.part").string(), "yours too");
    {
        OutFile f(path, OutFile::Mode::Atomic);
        f.write("new", 3);
        f.commit();
    }
    dropAppleDouble(path);
    CHECK(got(path) == "new");
    CHECK(got((dir / "._print.goo").string()) == "yours");
    CHECK(got((dir / "._print.goo.part").string()) == "yours too");
}

#if defined(__APPLE__)
namespace {

std::string shellQuoted(const std::string& s) {
    std::string out = "'";
    for (const char c : s) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

// A small disk image formatted as USB sticks are, mounted out of sight (no
// Finder window, not among the app's drives) in a folder of this test's
// own, for as long as this lives.
struct DiskImage {
    std::filesystem::path mount;
    bool mounted = false;
    DiskImage(const char* name, const std::string& format, const std::string& size) {
        const auto dir = emptyDir(name);
        mount = dir / "volume";
        std::filesystem::create_directories(mount);
        const std::string image = (dir / "image.dmg").string();
        mounted = std::system(("hdiutil create -quiet -size " + size + " -fs " + shellQuoted(format) +
                               " -volname FRUITTEST -layout NONE " + shellQuoted(image))
                                  .c_str()) == 0 &&
                  std::system(("hdiutil attach -quiet -nobrowse -noautoopen -mountpoint " +
                               shellQuoted(mount.string()) + " " + shellQuoted(image))
                                  .c_str()) == 0;
    }
    ~DiskImage() {
        if (mounted) std::system(("hdiutil detach -quiet -force " + shellQuoted(mount.string())).c_str());
    }
    DiskImage(const DiskImage&) = delete;
    DiskImage& operator=(const DiskImage&) = delete;
};

// Gives a file an extended attribute, as macOS gives every file an app
// makes one (com.apple.provenance): on FAT32 and exFAT, a "._" file.
bool tag(const std::string& path) {
    return setxattr(path.c_str(), "org.fruitslicer.test", "1", 1, 0, XATTR_NOFOLLOW) == 0;
}

std::set<std::string> attributes(const std::string& path) {
    char buf[4096];
    const ssize_t n = listxattr(path.c_str(), buf, sizeof buf, XATTR_NOFOLLOW);
    std::set<std::string> out;
    for (ssize_t i = 0; i < n; i += static_cast<ssize_t>(std::strlen(buf + i)) + 1) out.insert(buf + i);
    return out;
}

}  // namespace

TEST_CASE("macOS: a print saved to a FAT32 or exFAT drive has no ._ file beside it", "[jobs]") {
    // The printer would list "._print.goo" as a print of its own.
    const bool fat32 = GENERATE(true, false);
    const std::string format = fat32 ? "MS-DOS FAT32" : "ExFAT";
    DiskImage disk(fat32 ? "drive_fat32" : "drive_exfat", format, fat32 ? "40m" : "4m");
    if (!disk.mounted) SKIP("hdiutil could not make and mount a " << format << " disk image");
    const auto dir = disk.mount / "prints";  // macOS may add folders of its own at the top
    std::filesystem::create_directories(dir);
    const std::string to = (dir / "print.goo").string(), part = partPath(to);

    // Another print with a "._" file (an older save's, or Finder's): not this save's to touch.
    const std::string other = (dir / "other.goo").string();
    put(other, "other");
    REQUIRE(tag(other));
    if (!std::filesystem::exists(dir / "._other.goo")) SKIP("this macOS keeps attributes on " << format << " itself");
    auto with = [](std::set<std::string> s) {
        s.insert("._other.goo");
        s.insert("other.goo");
        return s;
    };

    {  // a new file
        OutFile f(to, OutFile::Mode::Atomic);
        REQUIRE(tag(f.writePath()));  // as macOS does when it is made
        CHECK(std::filesystem::exists(dir / "._print.goo.part"));
        f.write("first", 5);
        f.commit();
    }
    CHECK(got(to) == "first");
    CHECK(attributes(to).empty());
    CHECK(names(dir) == with({"print.goo"}));

    // Over an older one with a "._" file, as the Print step saves: staged,
    // read back, then put in place.
    REQUIRE(tag(to));
    {
        OutFile f(to, OutFile::Mode::Staged);
        REQUIRE(tag(f.writePath()));
        f.write("second", 6);
        f.commit();
    }
    CHECK(names(dir) == with({"._print.goo", "print.goo", "print.goo.part"}));  // the old one keeps its own
    replaceFile(part, to);
    CHECK(got(to) == "second");
    CHECK(names(dir) == with({"print.goo"}));

    // A file made some other way: its "._" file comes along, then goes.
    put(part, "third");
    REQUIRE(tag(part));
    replaceFile(part, to);
    CHECK(got(to) == "third");
    CHECK(attributes(to).empty());
    CHECK(names(dir) == with({"print.goo"}));

    // Where renaming over the old file is refused: it goes aside, then away, with its "._" file.
    REQUIRE(tag(to));
    put(part, "fourth");
    REQUIRE(tag(part));
    Renames r;
    r.refuse = [](const std::string&, const std::string& t) { return std::filesystem::exists(t); };
    replaceFile(part, to, r.fn());
    CHECK(got(to) == "fourth");
    CHECK(names(dir) == with({"print.goo"}));

    // A file that can't be replaced is kept as it was, attributes and all.
    REQUIRE(tag(to));
    put(part, "fifth");
    Renames refused;
    refused.refuse = [](const std::string&, const std::string&) { return true; };
    CHECK_THROWS(replaceFile(part, to, refused.fn()));
    CHECK(got(to) == "fourth");
    CHECK(attributes(to).count("org.fruitslicer.test") == 1);
    CHECK(names(dir) == with({"._print.goo", "print.goo"}));

    // Written in place (pictures, STL files).
    const std::string png = (dir / "picture.png").string();
    {
        OutFile f(png);
        REQUIRE(tag(png));
        f.write("png", 3);
        f.commit();
    }
    CHECK(names(dir) == with({"._print.goo", "print.goo", "picture.png"}));

    CHECK(got(other) == "other");
    CHECK(attributes(other).count("org.fruitslicer.test") == 1);
}
#endif

TEST_CASE("PNG files written from many threads at once are all valid", "[jobs]") {
    std::vector<uint8_t> px(32 * 16, 128);
    parallelFor(16, 8, [&](size_t i) {
        writePngGray((tmpDir() / ("t" + std::to_string(i) + ".png")).string(), 32, 16, px);
    });
    for (int i = 0; i < 16; ++i) {
        std::ifstream in(tmpDir() / ("t" + std::to_string(i) + ".png"), std::ios::binary);
        char sig[8];
        in.read(sig, 8);
        CHECK(static_cast<unsigned char>(sig[1]) == 'P');
    }
}
