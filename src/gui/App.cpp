// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "App.h"
#include "ViewCube.h"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>

#include <SDL3/SDL.h>

#include "core/Parallel.h"
#include "formats/GooExport.h"
#include "formats/GooSetup.h"
#include "mesh/ModelCheck.h"
#include "mesh/ModelLoad.h"
#include "mesh/StlIO.h"
#include "ops/MeshOps.h"
#if FRUIT_WIFI
#include "net/testing/MockPrinter.h"
#endif
#include "mesh/Primitives.h"
#include "support/SupportSettings.h"

#include "Dialogs.h"
#include "Format.h"
#include "Home.h"
#include "Icons.h"
#include "Log.h"
#include "Measure.h"
#include "PlateMarks.h"
#include "Setup.h"
#include "Theme.h"
#include "Widgets.h"
#include "platform/Platform.h"
#include "screens/JobParts.h"
#include "screens/Screens.h"

// The UI's Inter SemiBold, embedded with the app (Theme.cpp).
extern const std::uint8_t kFontInter_semibold[];
extern const std::size_t kFontInter_semibold_size;

namespace gui {

namespace {
std::string settingsFile() { return (std::filesystem::path(platform::dataDir()) / "settings.json").string(); }
std::string preferencesFile() { return (std::filesystem::path(platform::dataDir()) / "preferences.json").string(); }
}  // namespace

App::App(SDL_Window* window, AppOptions opts, std::function<void()> wake)
    : window_(window), opts_(opts), jobs_(wake), raft_jobs_(wake), plate_jobs_(std::move(wake)) {
    camera_.preset(ViewPreset::Angled);
    if (opts_.deterministic) {
        // Each scripted run starts from an empty scratch folder (never this machine's own).
        const std::filesystem::path scratch = dataFolder();
        std::error_code ec;
        if (scratch.filename() == "fruitslicer-script-data") std::filesystem::remove_all(scratch, ec);
    }
    // Scripted captures start from FruitSlicer's own settings, never this machine's.
    if (!opts_.deterministic) {
        printer_setup_ = loadPrinterSetup(settingsFile());
        recent_ = loadRecentJobs((std::filesystem::path(platform::dataDir()) / "recent.json").string());
        prefs_ = loadPreferences(preferencesFile());
        try {
            resins_ = firstResins(resinsDir(), settingsFile());
        } catch (const std::exception& e) {
            log::error("resins: " + std::string(e.what()));
        }
    }
    ab_record_ = loadABRecord((std::filesystem::path(abDir()) / "test.json").string());
    raft_presets_ = loadRaftPresets(raftPresetsFile());  // (a scripted run's scratch folder starts empty)
    if (resins_.empty()) {  // scripted runs, or a folder that can't be written
        Resin r;
        r.id = "my-resin";
        r.name = "My resin";
        resins_.push_back(r);
    }
    // New jobs stay with this resin until another is chosen (adding one doesn't change it).
    if (!resinById(printer_setup_.resin)) printer_setup_.resin = resins_.front().id;
    resin_selected_ = newJobResin().id;
    // The first launch starts with setup (Settings can run it again).
    if (!opts_.deterministic && !printer_setup_.setup_done) startSetup();
    fruit::setDefaultThreads(prefs_.cores);
}

App::~App() {
    freePictures();
    freeGooPictures();
    Renderer::freeTexture(layer_tex_);
    Renderer::freeTexture(orient_tex_[0]);
    Renderer::freeTexture(orient_tex_[1]);
    Renderer::freeTexture(open_picture_.tex);
    Renderer::freeTexture(raft_picture_);
    for (auto& [path, p] : job_pictures_) Renderer::freeTexture(p.tex);
    for (unsigned t : layout_pictures_) Renderer::freeTexture(t);
}

bool App::initGraphics(std::string* error) {
    gl_info_ = Renderer::glInfo();
    log::info("OpenGL: " + gl_info_);
    return renderer_.init(printer_, error);
}

void App::showError(std::string title, std::string message) {
    error_title_ = std::move(title);
    error_message_ = std::move(message);
    error_open_ = true;
    log::error(error_title_ + ": " + error_message_);
}

void App::frameModel() {
    if (!doc_ || doc_->parts().empty()) {
        camera_.frame({0, 0, 15}, 110);
        return;
    }
    const fruit::BBox3 b = doc_->placedBox();
    const fruit::Vec3 c = b.center();
    const fruit::Vec3 s = b.size();
    // Frame the model and the plate under it, so the lift stays readable.
    const double r = 0.5 * std::sqrt(s.x * s.x + s.y * s.y + (s.z + b.min.z) * (s.z + b.min.z));
    camera_.frame({static_cast<float>(c.x), static_cast<float>(c.y), static_cast<float>((b.max.z) / 2)},
                  static_cast<float>(std::max(r, 20.0)));
}

void App::glideFrom(const Camera& before) {
    // Scripted runs jump straight there: the same pictures every time.
    camera_.glideFrom(before, opts_.deterministic ? 0.0 : kViewGlideSeconds);
}

bool App::animating() const { return camera_.gliding(); }

void App::setView(ViewPreset v) {
    const Camera before = camera_;
    camera_.preset(v);
    view_ = v;
    view_set_ = true;
    frameModel();
    glideFrom(before);
}

void App::fitView() {
    const Camera before = camera_;
    frameModel();
    glideFrom(before);
}

void App::lookFromCube(V3 dir) {
    const int sides = (dir.x != 0) + (dir.y != 0) + (dir.z != 0);
    if (sides == 0) return;
    // The front and the right faces are the Front and Side views (a little from above).
    if (sides == 1 && dir.y < 0) {
        setView(ViewPreset::Front);
    } else if (sides == 1 && dir.x > 0) {
        setView(ViewPreset::Side);
    } else {
        const Camera before = camera_;
        camera_.lookFrom(dir);
        viewChanged();
        glideFrom(before);
    }
}

void App::clickViewCube(float x, float y) {
    const CubeSpot spot = cubeSpotAt(cubeFaces(camera_.view(), kCubeHalf), x, y);
    if (spot.face >= 0) lookFromCube(spot.dir);
}

void App::dragViewCube(float dx, float dy) {
    camera_.turn(-dx * kCubeDragDegPerPx, dy * kCubeDragDegPerPx);
    viewChanged();
}

namespace {
std::string recentFile() { return (std::filesystem::path(platform::dataDir()) / "recent.json").string(); }
}  // namespace

void App::openPath(const std::string& path) {
    // Already opening it (a second click, or Finder asking again): let that finish.
    const JobProgress p = jobs_.progress();
    if (p.running && p.name == "Opening " + std::filesystem::path(path).filename().string()) return;
    leaveJob([this, path] {
        if (isJobFile(path)) openJobFile(path);
        else openModel(path);
    });
}

void App::openModel(const std::string& path, bool add) {
    const std::string name = std::filesystem::path(path).filename().string();
    screen_ = Screen::Job;
    auto result = std::make_shared<std::shared_ptr<Document>>();
    const fruit::PrinterProfile printer = printer_;
    jobs_.start(
        "Opening " + name,
        [path, printer, result](const fruit::JobControl& ctl) { *result = loadDocument(path, printer, ctl); },
        [this, result, name, add](std::exception_ptr err) {
            if (!err) {
                checking_ = *result;
                adding_part_ = add && doc_ != nullptr;
                const fruit::PlateFit& f = checking_->fit();
                health_ = HealthDialog{};
                health_.open = true;
                // Full size first whenever it fits, turned a quarter if need be: the size it was drawn at.
                const bool full = f.fits || f.fits_turned;
                health_.choice = full ? SizeChoice::Full : SizeChoice::Largest;
                health_.custom_percent = full ? 100 : std::round(std::max(f.largest, f.largest_turned) * 100);
                return;
            }
            try {
                std::rethrow_exception(err);
            } catch (const fruit::Cancelled&) {
            } catch (const std::exception& e) {
                showError("Couldn't open " + name, e.what());
            }
        });
}

void App::openDialog() {
    platform::openFileDialog(window_, {{"3D models and FruitSlicer jobs", "stl;obj;3mf;fruitjob"}},
                             [this](const std::string& path) {
                                 if (!path.empty()) openPath(path);
                             });
}

void App::saveJob() {
    if (!doc_) return;
    if (doc_->job_path.empty()) saveJobAs();
    else saveJobTo(doc_->job_path);
}

void App::saveJobAs() {
    if (!doc_) return;
    const char* docs = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    const std::string start = !doc_->job_path.empty()
                                  ? doc_->job_path
                                  : (std::filesystem::path(docs ? docs : ".") / (doc_->name + ".fruitjob")).string();
    auto then = std::make_shared<std::function<void()>>(std::move(unsaved_.then));
    platform::saveFileDialog(window_, {{"FruitSlicer jobs", kJobExtension}}, start, [this, then](const std::string& path) {
        if (!path.empty()) saveJobTo(path, *then);
    });
}

void App::saveJobTo(const std::string& path, std::function<void()> then) {
    if (!doc_) return;
    auto snap = std::make_shared<const Document>(*doc_);
    const JobStamp stamp = doc_->stamp();
    std::weak_ptr<Document> target = doc_;
    const std::string name = std::filesystem::path(path).filename().string();
    jobs_.start(
        "Writing " + name, [snap, path](const fruit::JobControl&) { gui::saveJob(path, *snap); },
        [this, target, path, stamp, name, then](std::exception_ptr err) {
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't save " + name, e.what());
                }
                return;
            }
            const auto d = target.lock();
            if (!d) return;
            d->savedTo(path, stamp);
            log::info("job saved: " + path);
            remember(*d);
            if (then) then();
        });
}

void App::continueJob() {
    if (!doc_) return;
    const ContinueTo c = continueTo(*doc_);
    // While other work runs, only the place: making supports waits for it.
    if (c.make_supports && !jobs_.busy()) supportsNow();
    else goToStep(c.step);
}

void App::openDemo() {
    const std::filesystem::path dir = std::filesystem::path(dataFolder()) / "demo";
    const std::string path = (dir / "bracket.stl").string();
    try {
        std::filesystem::create_directories(dir);
        fruit::writeStl(path, demoModel());
    } catch (const std::exception& e) {
        showError("The demo bracket didn't open", e.what());
        return;
    }
    openPath(path);
}

unsigned App::openJobPicture() {
    if (!doc_ || doc_->partCount() == 0) return 0;
    const SupportState& s = doc_->supports;
    const void* sup = s.result && s.fresh(doc_->revision(), doc_->supportSettings()) ? s.result.get() : nullptr;
    // Another job, any edit or other supports draw it again.
    const std::weak_ptr<const Document>& was = open_picture_.doc;
    const bool same_job = !was.owner_before(doc_) && !doc_.owner_before(was) && !was.expired();
    if (open_picture_.tex == 0 || !same_job || open_picture_.stamp != doc_->revision() || open_picture_.supports != sup) {
        Renderer::freeTexture(open_picture_.tex);
        const JobPicture p = jobPicture(*doc_);
        open_picture_ = {p.empty() ? 0u : renderer_.uploadRgba(p.w, p.h, p.rgba), doc_->revision(), doc_, sup};
    }
    return open_picture_.tex;
}

unsigned App::recentJobPicture(const RecentJob& j) {
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(j.path, ec);
    if (ec) return 0;
    const std::int64_t stamp = static_cast<std::int64_t>(t.time_since_epoch().count());
    HomePicture& hp = job_pictures_[j.path];
    if (hp.stamp != stamp) {
        Renderer::freeTexture(hp.tex);
        const JobPicture p = loadJobPicture(j.path);
        hp = {p.empty() ? 0u : renderer_.uploadRgba(p.w, p.h, p.rgba), stamp, {}, nullptr};
    }
    return hp.tex;
}

void App::remember(const Document& d) {
    if (d.job_path.empty()) return;
    RecentJob r;
    r.path = d.job_path;
    r.name = d.name;
    const auto& s = d.supports;
    r.state = d.layersFresh() ? "layers cut" : s.fresh(d.revision(), d.supportSettings()) ? "supports ready"
                                                                                                    : "placed";
    r.parts = static_cast<int>(d.partCount());
    r.on_plate = d.partCount() > 0 && d.placement().on_plate;
    if (s.result && s.fresh(d.revision(), d.supportSettings())) {
        r.tips = static_cast<long>(s.result->tips);
        r.support_ml = s.result->support_ml;
    }
    if (opts_.deterministic) {
        r.when = "today";
    } else {
        const std::time_t t = std::time(nullptr);
        const std::tm tm = localTime(t);
        char b[32];
        std::strftime(b, sizeof b, "%Y-%m-%d %H:%M", &tm);
        r.when = b;
    }
    if (opts_.deterministic) {
        std::erase_if(recent_, [&](const RecentJob& x) { return x.path == r.path; });
        recent_.insert(recent_.begin(), r);
        return;
    }
    try {
        rememberJob(recentFile(), r);
    } catch (const std::exception& e) {
        log::error(std::string("recent jobs not saved: ") + e.what());
    }
    recent_ = loadRecentJobs(recentFile());
}

void App::openJobFile(const std::string& path) {
    const std::string name = std::filesystem::path(path).filename().string();
    auto out = std::make_shared<OpenedJob>();
    const fruit::PrinterProfile printer = printer_;
    jobs_.start(
        "Opening " + name, [path, printer, out](const fruit::JobControl& ctl) { *out = openJob(path, printer, ctl); },
        [this, out, name](std::exception_ptr err) {
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't open " + name, e.what());
                }
                return;
            }
            if (out->model_missing) {
                relink_ = RelinkDialog{};
                relink_.open = true;
                relink_.doc = out->doc;
                relink_.model_path = out->model_path;
                return;
            }
            installJob(out->doc);
        });
}

void App::installJob(std::shared_ptr<Document> d) {
    doc_ = std::move(d);
    forgetJobTools();
    checking_.reset();
    advanced_ = doc_->supports.choices.advanced;
    applyPrinterSetup();
    screen_ = Screen::Job;
    step_ = doc_->supports.fresh(doc_->revision(), doc_->supportSettings()) ? Step::Supports : Step::Model;
    orient_view_ = OrientView::Settings;
    advanced_open_ = false;
    raft_open_ = false;
    slicing_open_ = layer_height_open_ = false;
    frameModel();
    remember(*doc_);
    log::info("job opened: " + doc_->job_path);
}

void App::leaveJob(std::function<void()> then) {
    if (doc_ && doc_->unsaved()) {
        unsaved_ = UnsavedDialog{};
        unsaved_.open = true;
        if (doc_->saved) unsaved_.changes = changesSince(*doc_->saved, doc_->stamp());
        unsaved_.then = std::move(then);
        return;
    }
    if (then) then();
}

void App::answerUnsaved(UnsavedAnswer a) {
    unsaved_.open = false;
    switch (a) {
        case UnsavedAnswer::DontSave: {
            auto then = std::move(unsaved_.then);
            unsaved_ = UnsavedDialog{};
            if (then) then();
            break;
        }
        case UnsavedAnswer::Cancel: unsaved_ = UnsavedDialog{}; break;
        case UnsavedAnswer::Save:
            // Then carries on once saved; a cancelled save dialog drops it.
            if (doc_ && doc_->job_path.empty()) {
                saveJobAs();
            } else if (doc_) {
                auto then = std::move(unsaved_.then);
                saveJobTo(doc_->job_path, std::move(then));
            }
            unsaved_ = UnsavedDialog{};
            break;
    }
}

void App::relinkOpen() {
    if (!relink_.doc) return;
    if (relink_.find) {
        platform::openFileDialog(window_, {{"3D models", "stl;obj;3mf"}}, [this](const std::string& path) {
            if (!path.empty()) relinkTo(path);
        });
        return;
    }
    auto d = relink_.doc;
    relink_ = RelinkDialog{};
    installJob(d);
}

void App::relinkTo(const std::string& model_path) {
    if (!relink_.doc) return;
    auto d = relink_.doc;
    const std::string was = relink_.model_path;
    relink_ = RelinkDialog{};
    try {
        // Every part from that file; one it changed under takes the new file, and its supports go out of date.
        // Parts made in the app have no file, and keep what was made.
        const int changed = relinkParts(*d, was, model_path, fruit::loadModel(model_path));
        d->clearHistory();  // undo can't go back to the old file
        if (changed > 0) log::info("relinked to a changed model: " + model_path);
    } catch (const std::exception& e) {
        showError("Couldn't read that model", std::string(e.what()) + " The job keeps its own copy.");
    }
    installJob(d);
}

void App::relinkCancel() { relink_ = RelinkDialog{}; }

void App::requestQuit() {
    leaveJob([this] { quit_ = true; });
}

fruit::Placement App::healthPlacement() const {
    if (!checking_) return {};
    return sizeChoicePlacement(checking_->part().mesh(), checking_->printer, health_.choice, health_.custom_percent);
}

void App::chooseSize(SizeChoice c, double custom_percent) {
    health_.choice = c;
    if (c == SizeChoice::Custom && custom_percent > 0) health_.custom_percent = custom_percent;
}

void App::placeChecked() {
    if (!checking_) return;
    if (adding_part_ && doc_) {
        placeAddedPart();
        return;
    }
    adding_part_ = false;
    checking_->place(healthPlacement());
    doc_ = std::move(checking_);
    forgetJobTools();
    checking_.reset();
    doc_->supports.choices.advanced = advanced_;  // your support settings stay with you
    // New jobs start with the raft chosen for them on the Raft page.
    if (const fruit::RaftSpec* r = presetSpec(raft_presets_.new_jobs, raft_presets_)) {
        doc_->supports.choices.raft = *r;
        doc_->supports.choices.raft_preset.name = raft_presets_.new_jobs;
    }
    applyResin(*doc_, newJobResin());  // its print settings and measured values
    applyPrinterSetup();
    doc_->saved = doc_->stamp();  // nothing to save until something changes
    health_.open = false;
    advanced_open_ = false;
    raft_open_ = false;
    slicing_open_ = layer_height_open_ = false;
    step_ = Step::Model;
    orient_view_ = OrientView::Settings;
    screen_ = Screen::Job;
    log::info("placed " + doc_->name + " at " + std::to_string(doc_->placement().scale * 100) + " %");
    frameModel();
}

void App::cancelChecked() {
    checking_.reset();
    health_.open = false;
    adding_part_ = false;
}

void App::setScalePercent(double percent) {
    if (!doc_ || percent <= 0) return;
    fruit::Placement p = doc_->placement();
    p.scale = percent / 100.0;
    doc_->edit(p);
}

void App::setRotation(const fruit::Vec3& degrees) {
    if (!doc_) return;
    fruit::Placement p = doc_->placement();
    p.rotation_deg = degrees;
    doc_->edit(p);
}

void App::setPosition(const fruit::Vec2& mm) {
    if (!doc_ || placing()) return;
    fruit::Placement p = doc_->placement();
    p.offset = mm;
    doc_->edit(p);
}

void App::centreModel() { setPosition({0, 0}); }

void App::nudge(double dx_mm, double dy_mm) {
    if (!doc_) return;
    const fruit::Vec2 o = doc_->placement().offset;
    // To the nearest tenth, so nudges from a typed position stay tidy.
    setPosition({snapTo(o.x + dx_mm, 0.1), snapTo(o.y + dy_mm, 0.1)});
}

void App::turnQuarter() {
    if (!doc_ || placing()) return;
    doc_->edit(turnedQuarter(doc_->part().mesh(), doc_->placement(), doc_->printer));
}

void App::slideOntoPlate() {
    if (!doc_ || placing()) return;
    doc_->edit(slidOnto(doc_->part().mesh(), doc_->placement(), doc_->printer));
}

void App::mirrorModel(int axis) {
    if (!doc_ || placing()) return;
    doc_->mirror(axis);
}

void App::measureClick(const fruit::Vec3& on_plate) {
    if (!doc_) return;
    // The point is kept on the part it was picked on, whichever that is.
    const Part* part = doc_->findPart(partAt(on_plate));
    if (!part) return;
    if (!measureStillOn(measure_, *doc_)) measure_.clear();
    measure_.click(part->transform().inverse().apply(on_plate), part->id(), part->geometryId());
}

void App::clearMeasure() { measure_.clear(); }

bool App::measureShown() const { return doc_ && !measure_.empty() && measureStillOn(measure_, *doc_); }

bool App::handlesShown() const {
    // With Move or Rotate open: the arrows and curved arrows that place it.
    return doc_ && screen_ == Screen::Job &&
           ((step_ == Step::Model && model_tool_ == Tool::Move) ||
            (step_ == Step::Orient && orient_view_ == OrientView::Settings));
}

void App::beginPlacing(const HandleDrag& d) {
    if (!doc_ || !d.active()) return;
    handle_drag_ = d;
    doc_->beginDrag();
}

void App::previewPlacement(const fruit::Placement& p) {
    if (placing()) doc_->preview(p);
}

void App::endPlacing() {
    if (placing()) doc_->endDrag();
    handle_drag_ = HandleDrag{};
    lifting_ = lift_held_ = false;
}

void App::cancelPlacing() {
    if (placing()) {
        doc_->cancelDrag();
        mouse_spent_ = true;  // the button still held turns nothing until it is let go
    }
    handle_drag_ = HandleDrag{};
    lifting_ = lift_held_ = false;
}

void App::dragHandleBy(Handle h, double amount, bool snap) {
    if (!doc_ || h == Handle::None) return;
    HandleDrag d;
    d.handle = h;
    d.start = doc_->placement();
    d.frame = handleFrame(doc_->part().box());
    d.now = d.start;
    beginPlacing(d);
    // In a few moves, as a hand would, then let go: one undo step.
    for (int i = 1; i <= 4; ++i) previewPlacement(draggedBy(d.start, h, amount * i / 4, snap));
    endPlacing();
}

void App::setOnPlate(bool on_plate) {
    if (!doc_) return;
    if (supportsForPart()) {
        if (doc_->placement().on_plate == on_plate) return;
        fruit::Placement p = doc_->placement();
        p.on_plate = on_plate;
        doc_->edit(p);
    } else {
        // Every part that has the job's: a part on the plate (or on a raft) of its own stays.
        const bool was = doc_->jobLift().on_plate;
        if (was == on_plate) return;
        doc_->editParts([&](PartsEdit& e) {
            for (PartState& s : e.parts())
                if (s.placement.on_plate == was) s.placement.on_plate = on_plate;
            e.job.on_plate = on_plate;
        });
    }
    frameModel();
}

void App::scaleToFit() {
    if (!doc_) return;
    const fruit::PlateFit& f = doc_->fit();
    fruit::Placement p = doc_->placement();
    // Largest at the current rotation, or a quarter turn more if that is
    // larger. Both are absolute scales (1.0 = 100 %).
    if (f.largest_turned > f.largest) {
        p.rotation_deg = turnAbout(p.rotation_deg, 2, 90);
        p.scale = f.largest_turned;
    } else {
        p.scale = f.largest;
    }
    p.offset = {0, 0};  // the largest that fits only fits in the middle
    doc_->edit(p);
    frameModel();
}

Need App::needFor(Step s) const { return doc_ ? gui::needFor(*doc_, s) : Need::Fit; }

void App::goToStep(Step s) {
    if (!canGoTo(s)) return;
    if (placing()) endPlacing();
    if (s != step_) {
        advanced_open_ = false;
        raft_open_ = false;
        slicing_open_ = layer_height_open_ = false;
        tip_editing_ = false;
        tool_panel_ = true;  // a place opens with its panel showing
    }
    step_ = s;
    if (!inLayersMode(s)) prepare_step_ = s;
    screen_ = Screen::Job;
    if (s == Step::Orient &&
        (orient_view_ == OrientView::Hollow || !(doc_ && doc_->orient().resultsFresh(doc_->part().revision()))))
        orient_view_ = OrientView::Settings;
}

void App::openTool(Tool t) {
    if (!doc_) return;
    if (t != Tool::None && t == tool() && tool_panel_ && !inLayersMode(step_)) {
        tool_panel_ = false;  // its panel was open: close it, stay where it is
        return;
    }
    switch (t) {
        case Tool::Rotate: goToStep(Step::Orient); break;
        case Tool::Supports: goToStep(Step::Supports); break;
        case Tool::Hollow: showHollow(); break;
        default:
            goToStep(Step::Model);
            model_tool_ = t;
            break;
    }
    tool_panel_ = t != Tool::None;
}

void App::goToPrepare() { goToStep(prepare_step_); }

void App::supportsNow() {
    if (!doc_) return;
    goToStep(Step::Supports);
    if (needFor(Step::Supports) == Need::Nothing &&
        !doc_->supports.fresh(doc_->revision(), doc_->supportSettings()))
        generateSupports();
}

namespace {

// A printer-frame direction in the model's own frame (rotation only).
fruit::Vec3 toModel(const fruit::Placement& p, const fruit::Vec3& d) {
    const fruit::Transform r = fruit::placementRotation(p);
    return fruit::normalized({r.m[0][0] * d.x + r.m[1][0] * d.y + r.m[2][0] * d.z,
                              r.m[0][1] * d.x + r.m[1][1] * d.y + r.m[2][1] * d.z,
                              r.m[0][2] * d.x + r.m[1][2] * d.y + r.m[2][2] * d.z});
}

}  // namespace

bool App::sidePicked(Side s) const {
    if (!doc_) return false;
    const fruit::Vec3 d = sideDirection(s);
    for (const fruit::Vec3& v : visibleInPrinter(doc_->orient().visible, doc_->placement()))
        if (fruit::dot(v, d) > 0.9) return true;
    return false;
}

void App::toggleSide(Side s) {
    if (!doc_) return;
    OrientState& o = doc_->orient();
    const fruit::Vec3 d = sideDirection(s);
    const auto in_printer = visibleInPrinter(o.visible, doc_->placement());
    bool removed = false;
    for (std::size_t i = in_printer.size(); i-- > 0;)
        if (fruit::dot(in_printer[i], d) > 0.9) {
            o.visible.erase(o.visible.begin() + static_cast<std::ptrdiff_t>(i));
            removed = true;
        }
    if (!removed) o.visible.push_back(toModel(doc_->placement(), d));  // sticks to the model when it turns
    ++o.settings;
    o.decided = false;
}

void App::clearSides() {
    if (!doc_ || doc_->orient().visible.empty()) return;
    doc_->orient().visible.clear();
    ++doc_->orient().settings;
    doc_->orient().decided = false;
}

void App::maintain() {
    // A drag whose control went (a search finished, another screen, the panel closed) ends here: the lift
    // slider's when it no longer says it is held, a handle's when its handles are not shown.
    if (lifting_) {
        if (!lift_held_) endPlacing();
        lift_held_ = false;
    } else if (placing() && !handlesShown()) {
        endPlacing();
    }
    if (placing()) return;  // nothing starts while a handle is held: the placement changes every frame
    // The background checks (the Collisions check with several parts, the replay of the print) give way: the
    // work below cancels them, and they start again after.
    const auto busy = [this] {
        return jobs_.busy() && !checkingCollisions() && !checkingRisk() && !countingTips() && !makingSupportsAhead() &&
               !warmingTipEdits();
    };
    if (doc_ && screen_ == Screen::Job && step_ == Step::Layers && !busy()) {
        // Cut the layers for the current supports, once per supports result
        // and height correction.
        const auto& sup = doc_->supports.result;
        const int base = baseLayers(*doc_, kLayerHeight);
        if (sup && !doc_->layersFresh() && (sliced_for_ != sup || sliced_base_ != base) &&
            doc_->supports.fresh(doc_->revision(), doc_->supportSettings())) {
            sliced_for_ = sup;
            sliced_base_ = base;
            auto snap = std::make_shared<const Document>(*doc_);
            auto out = std::make_shared<LayerResult>();
            const double raft = sup->tree.raft_top;  // the tallest raft (0: none)
            std::weak_ptr<Document> target = doc_;
            jobs_.start(
                "Cutting layers",
                [snap, sup, raft, out](const fruit::JobControl& ctl) {
                    *out = sliceLayers(*snap, sup->mesh, raft, ctl, sup->hollow);
                },
                [this, target, sup, out](std::exception_ptr err) {
                    const auto d = target.lock();
                    if (!d) return;
                    if (err) {
                        try {
                            std::rethrow_exception(err);
                        } catch (const fruit::Cancelled&) {
                        } catch (const std::exception& e) {
                            showError("Couldn't cut the layers", e.what());
                        }
                        return;
                    }
                    d->layers.result = std::make_shared<const LayerResult>(std::move(*out));
                    d->layers.for_supports = sup;
                    d->layers.cut_with = d->print.settings;
                    d->layers.current = -1;
                    log::info("layers: " + std::to_string(d->layers.result->layers->size()) + " in " +
                              std::to_string(d->layers.result->seconds) + " s");
                });
        }
        return;
    }
    if (!doc_ || screen_ != Screen::Job || step_ != Step::Orient || busy()) return;
    if (orient_view_ == OrientView::Hollow) {
        planHollowPreview();
        if (busy()) return;
    }
    // How the selected part sits (part revisions are never shared between parts).
    OrientState& o = doc_->orient();
    const int part = doc_->selectedId(), rev = doc_->part().revision(), settings = o.settings;
    if (o.nowFresh(rev) || (scored_revision_ == rev && scored_settings_ == settings)) return;
    scored_revision_ = rev;
    scored_settings_ = settings;
    // The worker gets its own copy: the job can keep changing meanwhile.
    auto snap = std::make_shared<const Document>(*doc_);
    auto out = std::make_shared<OrientMetrics>();
    std::weak_ptr<Document> target = doc_;
    jobs_.start(
        "Scoring how it sits",
        [snap, out](const fruit::JobControl& ctl) { *out = measure(*snap, snap->orient().visible, ctl); },
        [this, target, out, part, rev, settings](std::exception_ptr err) {
            const auto d = target.lock();
            if (!d) return;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't score the model", e.what());
                }
                return;
            }
            OrientState& o = d->orientOf(part);
            o.now = *out;
            o.now_revision = rev;
            o.now_settings = settings;
            // Scored: the guard against scoring this revision again is for a
            // score that failed. Kept, it would stop the score coming back
            // after an undo returns to this revision once another (a rotation
            // used from the search) has replaced it.
            if (scored_revision_ == rev && scored_settings_ == settings) scored_revision_ = -1;
        });
}

void App::findOrientation() {
    if (!doc_ || !doc_->fit().fits_centred) return;  // where it stands doesn't matter to the search
    auto snap = std::make_shared<const Document>(*doc_);
    auto out = std::make_shared<OrientSearch>();
    const int part = doc_->selectedId(), rev = doc_->part().revision(), settings = doc_->orient().settings;
    std::weak_ptr<Document> target = doc_;
    jobs_.start(
        "Finding the best orientation",
        [snap, out](const fruit::JobControl& ctl) { *out = search(*snap, snap->orient().visible, ctl); },
        [this, target, out, part, rev, settings](std::exception_ptr err) {
            const auto d = target.lock();
            if (!d) return;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't search for a better orientation", e.what());
                }
                return;
            }
            auto res = std::make_shared<const OrientSearch>(std::move(*out));
            OrientState& o = d->orientOf(part);
            o.results = res;
            o.results_revision = rev;
            o.results_settings = settings;
            // How it sits now, as the search found it: with its supports' own
            // tips and what the replay of its print finds.
            o.now = res->now.m;
            o.now_revision = rev;
            o.now_settings = settings;
            if (d == doc_ && step_ == Step::Orient && d->selectedId() == part) orient_view_ = OrientView::Results;
            log::info("orientation search: " + std::to_string(res->options.size()) + " better options in " +
                      std::to_string(res->seconds) + " s");
        });
}

void App::useOrientation(int option) {
    if (!doc_) return;
    OrientState& o = doc_->orient();
    if (option >= 0 && o.results && option < static_cast<int>(o.results->options.size())) {
        const OrientOption& op = o.results->options[static_cast<std::size_t>(option)];
        fruit::Placement p = doc_->placement();
        p.rotation_deg = op.rotation_deg;
        doc_->edit(slidOnto(doc_->part().mesh(), p, doc_->printer));  // kept where it is, if it fits there
        // Its numbers came from the same planner: no need to score it again.
        o.now = op.m;
        o.now_revision = doc_->part().revision();
        o.now_settings = o.settings;
        frameModel();
    }
    o.decided = true;
    orient_view_ = OrientView::Settings;
}

void App::showHollow() {
    if (!doc_) return;
    goToStep(Step::Orient);
    orient_view_ = OrientView::Hollow;
    tool_panel_ = true;
    planHollowPreview();
}

bool App::planningHollow() const { return jobs_.busy() && jobs_.progress().name == "Finding hollows"; }

void App::planHollowPreview() {
    if (!doc_ || !doc_->fitsCentred()) return;
    const HollowState& hs = doc_->hollow;
    const int rev = doc_->revision();
    if (hs.planFresh(rev)) return;
    if (hollow_tried_revision_ == rev && hollow_tried_choices_ == hs.choices && hollow_tried_manual_ == hs.manual &&
        hollow_tried_accepted_ == hs.accepted && hollow_tried_vents_ == hs.vents)
        return;  // being made, or it failed
    if (jobs_.busy() && !planningHollow() && !checkingCollisions() && !checkingRisk()) return;
    hollow_tried_revision_ = rev;
    hollow_tried_choices_ = hs.choices;
    hollow_tried_manual_ = hs.manual;
    hollow_tried_accepted_ = hs.accepted;
    hollow_tried_vents_ = hs.vents;
    const int generation = ++hollow_generation_;
    auto snap = std::make_shared<const Document>(*doc_);
    auto out = std::make_shared<HollowPlan>();
    const HollowChoices c = hs.choices;
    const std::vector<fruit::DrainHole> manual = hs.manual;
    std::weak_ptr<Document> target = doc_;
    jobs_.start(
        "Finding hollows",
        [snap, out, c, manual](const fruit::JobControl& ctl) { *out = planHollow(*snap, c, manual, kLayerHeight, ctl); },
        [this, target, out, rev, generation](std::exception_ptr err) {
            const auto d = target.lock();
            if (!d) return;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                    if (generation == hollow_generation_) hollow_tried_revision_ = -1;  // made again when wanted
                } catch (const std::exception& e) {
                    showError("Couldn't look for hollows", e.what());
                }
                return;
            }
            d->hollow.plan = std::make_shared<const HollowPlan>(std::move(*out));
            d->hollow.plan_revision = rev;
            // The hollow chosen may be gone (the model turned, say).
            if (d == doc_ && hollow_selected_ >= static_cast<int>(d->hollow.plan->closed.cavities.size()))
                hollow_selected_ = -1;
            log::info("hollow: " + std::to_string(d->hollow.plan->cavities().cavities.size()) + " hollows, " +
                      std::to_string(d->hollow.plan->holes.size()) + " holes in " +
                      std::to_string(d->hollow.plan->seconds) + " s");
        });
}

void App::setHollowChoices(const HollowChoices& c) {
    if (!doc_ || doc_->hollow.choices == c) return;
    // One diameter for every hole, those placed by hand too.
    if (c.hole_diameter != doc_->hollow.choices.hole_diameter)
        for (fruit::DrainHole& h : doc_->hollow.manual) h.diameter = c.hole_diameter;
    doc_->hollow.choices = c;
    if (doc_->hollow.applied) ++doc_->hollow.settings;
    planHollowPreview();
}

void App::applyHollow() {
    if (!doc_) return;
    doc_->hollow.applied = true;
    ++doc_->hollow.settings;
}

void App::addHoleAt(const fruit::Vec3& pos, const fruit::Vec3& normal) {
    if (!doc_) return;
    const int part = partAt(pos);
    const Part* on = doc_->findPart(part);
    if (!on) return;
    const fruit::Transform to_model = on->transform().inverse();  // the part it goes into
    fruit::DrainHole h;
    h.at = to_model.apply(pos);
    h.axis = fruit::normalized(to_model.applyLinear(-normal));  // into the model
    h.diameter = doc_->hollow.choices.hole_diameter;
    h.part = part;
    doc_->hollow.manual.push_back(h);
    if (doc_->hollow.applied) ++doc_->hollow.settings;
    planHollowPreview();
}

bool App::acceptHollow(std::size_t i, bool accept) {
    if (!doc_) return false;
    HollowState& hs = doc_->hollow;
    if (!hs.planFresh(doc_->revision()) || i >= hs.plan->closed.cavities.size()) return false;
    const HollowPlan& p = *hs.plan;
    const PartFrames frames = doc_->frames();
    std::vector<AcceptedHollow> next;
    for (const AcceptedHollow& a : hs.accepted)
        if (!acceptedIs(a, p.closed, i, frames, p.layer_height)) next.push_back(a);  // drop what is there for it
    if (accept) next.push_back(acceptedFor(*doc_, p, i));
    if (next == hs.accepted) return true;
    hs.accepted = std::move(next);
    // Holes and filling now leave it (or take it back): what prints changes.
    if (hs.applied) ++hs.settings;
    planHollowPreview();
    return true;
}

void App::selectHollow(int i, bool frame) {
    if (!doc_) return;
    const HollowState& hs = doc_->hollow;
    const HollowPlan* p = hs.plan && hs.plan_revision == doc_->revision() ? hs.plan.get() : nullptr;
    if (!p || i < 0 || i >= static_cast<int>(p->closed.cavities.size())) {
        hollow_selected_ = -1;
        return;
    }
    hollow_selected_ = i;
    // The cut goes through it, on the axis it is on.
    HollowCut cut = hollow_cut_;
    cut.at = hollowCutAt(*p, i, cut.axis);
    setHollowCut(cut);
    if (!frame) return;
    // Its room, and the plate under it, in view.
    const fruit::Cavity& c = p->closed.cavities[static_cast<std::size_t>(i)];
    fruit::BBox2 box;
    for (std::size_t L = static_cast<std::size_t>(c.first_layer); L <= static_cast<std::size_t>(c.last_layer) && L < p->closed.pieces.size(); ++L)
        for (const fruit::InteriorPiece& k : p->closed.pieces[L])
            if (k.cavity == i) box.extend(fruit::bbox(p->closed.piece(L, k)));
    if (box.empty()) return;
    const double z0 = c.first_layer * p->layer_height, z1 = (c.last_layer + 1) * p->layer_height;
    const fruit::Vec3 mid{(box.min.x + box.max.x) / 2, (box.min.y + box.max.y) / 2, (z0 + z1) / 2};
    const double r = 0.5 * std::sqrt(box.size().x * box.size().x + box.size().y * box.size().y + (z1 - z0) * (z1 - z0));
    // Not so close that what is round it is lost.
    const fruit::BBox3 all = doc_->placedBox();
    const double whole = 0.5 * fruit::norm(all.max - all.min);
    const Camera before = camera_;
    camera_.frame({static_cast<float>(mid.x), static_cast<float>(mid.y), static_cast<float>(mid.z)},
                  static_cast<float>(std::max({1.3 * r + 2, 0.4 * whole, 10.0})));
    view_set_ = false;
    glideFrom(before);
}

int App::pickHollow(const fruit::Vec3& o, const fruit::Vec3& d) {
    if (!doc_) return -1;
    const HollowState& hs = doc_->hollow;
    if (!hs.plan || hs.plan_revision != doc_->revision()) return -1;
    const HollowPlan& p = *hs.plan;
    const fruit::HollowResult& own = p.closed;
    const double h = p.layer_height;
    auto inside = [&](const fruit::Vec3& q) {
        if (q.z < 0 || !(h > 0)) return -1;
        return own.cavityAt(static_cast<std::size_t>(q.z / h), q.xy());
    };
    const bool cut = cut_for_ != nullptr;
    const fruit::Vec3 n = cut_normal_;
    auto cutAway = [&](const fruit::Vec3& q) { return cut && fruit::dot(n, q - cut_mid_) > 1e-6; };
    // The cut first: it is drawn over the model.
    if (cut) {
        const double along = fruit::dot(n, d);
        if (std::abs(along) > 1e-9) {
            const double t = fruit::dot(n, cut_mid_ - o) / along;
            if (t > 0) {
                const fruit::Vec3 q = o + d * t;
                if (const int k = inside(q); k >= 0) return k;
                // On the section of the model: nothing behind it shows.
                if (q.z >= 0 && p.solid && q.z < p.solid->size() * h) {
                    const std::size_t L = static_cast<std::size_t>(q.z / h);
                    for (const fruit::ExPolygon& e : fruit::toExPolygons(p.solid->slices[L]))
                        if (fruit::ExPolygon{e.contour, {}}.contains(q.xy())) return -1;
                }
            }
        }
    }
    // The model's faces, those on the side shown.
    const fruit::AabbTree& tree = pickTree();
    const fruit::TriangleMesh* mesh = tree.mesh();
    if (!mesh) return -1;
    double t0 = 0;
    for (int k = 0; k < 64; ++k) {
        const auto hit = tree.raycast(o, d, 1e30, t0);
        if (!hit) return -1;
        if (!cutAway(hit->point)) {
            const fruit::Vec3 n = mesh->faceNormal(static_cast<std::size_t>(hit->face));
            for (const double e : {0.05, 0.2})
                if (const int c = inside(hit->point + n * e); c >= 0) return c;
            return -1;
        }
        t0 = hit->t + 1e-6;
    }
    return -1;
}

bool App::addVent(std::size_t i) {
    if (!doc_) return false;
    HollowState& hs = doc_->hollow;
    if (!hs.planFresh(doc_->revision()) || i >= hs.plan->vent_for.size() || !hs.plan->vent_for[i]) return false;
    hs.vents.push_back(*hs.plan->vent_for[i]);
    if (hs.applied) ++hs.settings;
    planHollowPreview();
    return true;
}

void App::removeVents(std::size_t i) {
    if (!doc_) return;
    HollowState& hs = doc_->hollow;
    if (!hs.planFresh(doc_->revision())) return;
    const HollowPlan& p = *hs.plan;
    std::vector<fruit::DrainHole> next;
    for (const fruit::DrainHole& v : hs.vents) {
        bool into = false;
        for (std::size_t k = 0; k < p.holes.size() && k < p.into_own.size(); ++k)
            into = into || (p.holes[k].vent && p.holes[k].part == v.part && p.holes[k].at == v.at &&
                            p.into_own[k] == static_cast<int>(i));
        if (!into) next.push_back(v);
    }
    if (next == hs.vents) return;
    hs.vents = std::move(next);
    if (hs.applied) ++hs.settings;
    planHollowPreview();
}

namespace {
const char* const kTiltJob = "Finding a tilt";
}

bool App::findingTilt() const { return jobs_.busy() && jobs_.progress().name == kTiltJob; }

void App::findCupTilt(std::size_t i) {
    if (!doc_ || jobs_.busy()) return;
    const HollowState& hs = doc_->hollow;
    if (!hs.plan || hs.plan_revision != doc_->revision() || i >= hs.plan->closed.cavities.size()) return;
    const fruit::Vec3 at = cavityLabelAt(hs.plan->closed, i, hs.plan->layer_height);
    const int part = doc_->partNear(at);
    auto snap = std::make_shared<const Document>(*doc_);
    auto out = std::make_shared<CupTilt>();
    const int rev = doc_->revision();
    std::weak_ptr<Document> target = doc_;
    jobs_.start(
        kTiltJob, [snap, out, part](const fruit::JobControl& ctl) { *out = gui::findCupTilt(*snap, part, ctl); },
        [this, target, out, rev](std::exception_ptr err) {
            const auto d = target.lock();
            if (!d) return;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't find a tilt", e.what());
                }
                return;
            }
            d->hollow.tilt = std::make_shared<const CupTilt>(std::move(*out));
            d->hollow.tilt_revision = rev;
            log::info("tilt: " + std::to_string(d->hollow.tilt->tries.size()) + " angles in " +
                      std::to_string(d->hollow.tilt->seconds) + " s");
        });
}

void App::useCupTilt(const CupTiltTry& t) {
    if (!doc_ || !doc_->hollow.tilt) return;
    const int part = doc_->hollow.tilt->part;
    if (!doc_->findPart(part)) return;
    doc_->select(part);
    fruit::Placement p = doc_->placement();
    p.rotation_deg = t.rotation_deg;
    if (p.on_plate) p.elevation = fruit::Placement{}.elevation;
    p.on_plate = false;  // tilted, it stands on supports
    doc_->edit(slidOnto(doc_->part().mesh(), p, doc_->printer));  // kept where it is, if it fits there
    hollow_selected_ = -1;
    frameModel();
    planHollowPreview();
}

void App::removeHole(int index) {
    if (!doc_ || index < 0 || index >= static_cast<int>(doc_->hollow.manual.size())) return;
    doc_->hollow.manual.erase(doc_->hollow.manual.begin() + index);
    if (doc_->hollow.applied) ++doc_->hollow.settings;
    planHollowPreview();
}

namespace {
const char* const kAheadJob = "Getting supports ready";
const char* const kSupportsJob = "Generating supports";
}  // namespace

void App::generateSupports() {
    if (!doc_ || !doc_->fits()) return;
    advanced_open_ = false;  // the run shows in the 3D view
    raft_open_ = false;
    slicing_open_ = layer_height_open_ = false;
    const SupportInputs now = supportInputs();
    std::weak_ptr<Document> target = doc_;
    // When it ends: the supports made, for the job as it was then.
    auto done = [this, target, rev = now.revision, settings = now.settings](std::shared_ptr<SupportResult> out) {
        return [this, target, out, rev, settings](std::exception_ptr err) {
            const auto d = target.lock();
            if (!d) return;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't generate supports", e.what());
                }
                return;
            }
            installSupports(d, std::make_shared<const SupportResult>(std::move(*out)), rev, settings);
        };
    };
    // Made ahead for the job as it is now: shown at once.
    if (ahead_ && ahead_for_ && *ahead_for_ == now) {
        installSupports(doc_, std::move(ahead_), now.revision, now.settings);
        ahead_.reset();
        ahead_for_.reset();
        return;
    }
    // Being made ahead for it: this takes that over (nothing starts again).
    if (makingSupportsAhead() && ahead_tried_ && *ahead_tried_ == now && ahead_out_ &&
        jobs_.claim(kAheadJob, kSupportsJob, done(ahead_out_)))
        return;
    auto snap = std::make_shared<const Document>(*doc_);
    auto out = std::make_shared<SupportResult>();
    const SupportSetup setup = doc_->supports.setup();
    const std::vector<TipEdit> edits = doc_->supports.edits;  // hand edits stay: they apply again
    jobs_.start(
        kSupportsJob,
        [snap, out, setup, edits, cache = plan_cache_](const fruit::JobControl& ctl) {
            *out = generate(*snap, setup, snap->visibleInPrinter(), ctl, edits, true, cache.get());
        },
        done(out));
}

void App::installSupports(const std::shared_ptr<Document>& d, std::shared_ptr<const SupportResult> r, int rev,
                          std::int64_t settings) {
    SupportState& s = d->supports;
    if (s.result) {
        s.before_tips = s.result->tips;
        s.before_ml = s.result->support_ml;
    }
    s.result = std::move(r);
    s.result_revision = rev;
    s.result_settings = settings;
    s.selected_tip = -1;
    log::info("supports: " + std::to_string(s.result->tips) + " tips, " + std::to_string(s.result->pillars) +
              " pillars, " + strf("%.2f ml of resin (%.2f ml added up piece by piece)", s.result->support_ml,
                                  s.result->support_sum_ml) +
              " in " + std::to_string(s.result->seconds) + " s");
    // Layers whose slots couldn't be found (the closing came out smaller than the layer): none of them kept tips out.
    if (s.result->details && s.result->details->unclosedLayers() > 0)
        log::info("supports: " + std::to_string(s.result->details->unclosedLayers()) +
                  " layer(s) of fine detail could not be closed over their slots; no slots were found on them");
}

bool App::SupportInputs::operator==(const SupportInputs& o) const {
    if (visible.size() != o.visible.size()) return false;
    for (std::size_t i = 0; i < visible.size(); ++i)
        if (visible[i].x != o.visible[i].x || visible[i].y != o.visible[i].y || visible[i].z != o.visible[i].z)
            return false;
    return revision == o.revision && settings == o.settings && setup == o.setup && edits == o.edits &&
           bottom_layers == o.bottom_layers && transition_layers == o.transition_layers && pixel == o.pixel &&
           plate_hold == o.plate_hold;
}

App::SupportInputs App::supportInputs() const {
    SupportInputs k;
    k.revision = doc_->revision();
    k.settings = doc_->supportSettings();
    k.setup = doc_->supports.setup();
    k.edits = doc_->supports.edits;
    k.visible = doc_->visibleInPrinter();
    k.bottom_layers = doc_->printer.bottom_layers;
    k.transition_layers = doc_->printer.transition_layers;
    k.pixel = doc_->printer.pixelX() * doc_->printer.pixelY();
    k.plate_hold = modelInBottomLayers(*doc_);
    return k;
}

std::optional<App::SupportInputs> App::aheadKey() const {
    if (!doc_ || screen_ != Screen::Job || step_ != Step::Supports || tip_editing_ || !doc_->fits()) return std::nullopt;
    // Made already for the job as it is: nothing to make.
    if (doc_->supports.fresh(doc_->revision(), doc_->supportSettings())) return std::nullopt;
    return supportInputs();
}

bool App::makingSupportsAhead() const { return jobs_.busy() && jobs_.progress().name == kAheadJob; }

void App::startSupportsAhead() {
    const auto key = aheadKey();
    if (makingSupportsAhead()) {
        // Made for a job that has changed since, or with the Supports step left: it stops.
        if (!key || !(ahead_tried_ && *ahead_tried_ == *key)) jobs_.cancel();
        return;
    }
    if (!key || (ahead_for_ && *ahead_for_ == *key) || (ahead_tried_ && *ahead_tried_ == *key)) return;
    // Once the job has been as it is for half a second: a control being
    // dragged through its stops starts nothing at each. (Scripts: at once.)
    if (!opts_.deterministic) {
        const double now = static_cast<double>(SDL_GetTicks()) / 1000.0;
        if (!(ahead_seen_ && *ahead_seen_ == *key)) {
            ahead_seen_ = key;
            ahead_seen_at_ = now;
            return;
        }
        if (now - ahead_seen_at_ < 0.5) return;
    }
    if (jobs_.busy() || jobs_.stopping()) return;  // the work running now comes first; one at a time in the background
    ahead_tried_ = key;
    ahead_.reset();  // one kept aside at a time
    ahead_for_.reset();
    const int generation = ++ahead_generation_;
    auto snap = std::make_shared<const Document>(*doc_);
    auto out = std::make_shared<SupportResult>();
    ahead_out_ = out;
    // The plans the tip counts made for each part's stop, when they were made for these inputs.
    std::shared_ptr<const JobPlan> plans;
    SupportInputs centre = *key;
    centre.setup = centred(key->setup);
    if (tip_plans_for_ && *tip_plans_for_ == centre) {
        auto known = std::make_shared<JobPlan>();
        for (const auto& [id, by_stop] : tip_plans_)
            (*known)[id] = by_stop[static_cast<std::size_t>(std::clamp(key->setup.forPart(id).how_many, 1, kQuickStops) - 1)];
        plans = std::move(known);
    }
    const SupportSetup setup = key->setup;
    const std::vector<TipEdit> edits = key->edits;
    std::weak_ptr<Document> target = doc_;
    jobs_.startGivingWay(
        kAheadJob,
        [snap, out, setup, edits, plans, cache = plan_cache_](const fruit::JobControl& ctl) {
            const auto t0 = std::chrono::steady_clock::now();
            *out = finishWithEdits(
                *snap, setup,
                planJob(*snap, setup, snap->visibleInPrinter(), ctl.sub(0.0, kPlanShare, "plan"), edits, plans.get(),
                        cache.get()),
                edits, ctl.sub(kPlanShare, 1.0, "make"));
            out->seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        },
        [this, target, out, key, generation](std::exception_ptr err) {
            if (!target.lock()) return;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                    if (generation == ahead_generation_) ahead_tried_.reset();  // made again when wanted
                } catch (const std::exception& e) {
                    log::info(std::string("supports ahead: ") + e.what());
                }
                return;
            }
            if (generation != ahead_generation_) return;
            ahead_ = std::make_shared<const SupportResult>(std::move(*out));
            ahead_for_ = key;
        });
}

bool App::supportsForPart() const { return supports_for_part_ && doc_ && doc_->partCount() > 1; }

SupportChoices App::supportChoicesShown() const {
    if (!doc_) return {};
    return supportsForPart() ? doc_->supports.setup().forPart(doc_->selectedId()) : doc_->supports.choices;
}

namespace {

// Own values that are the job's go, and so do parts left with none.
void tidyOwn(SupportState& s) {
    SupportSetup t = s.setup();
    tidy(t);
    s.own = std::move(t.own);
    s.shared = std::move(t.shared);
}

// The raft `part` stands on as chosen (null: on the plate).
const RaftGroup* raftWith(const std::vector<RaftGroup>& rafts, int part) {
    for (const RaftGroup& g : rafts)
        if (std::find(g.parts.begin(), g.parts.end(), part) != g.parts.end()) return &g;
    return nullptr;
}

}  // namespace

void App::setJobChoices(const SupportChoices& c) {
    if (!doc_) return;
    doc_->supports.choices = c;
    tidyOwn(doc_->supports);
}

void App::setSupportChoices(const SupportChoices& c) {
    if (!doc_) return;
    if (!supportsForPart()) {
        setJobChoices(c);
        return;
    }
    SupportState& s = doc_->supports;
    const int id = doc_->selectedId();
    const SupportChoices& job = s.choices;
    const SupportChoices before = s.setup().forPart(id);
    PartChoices& o = s.own[id];
    o.how_many = c.how_many;
    o.usual_tip = c.usual_tip;
    o.look_further = c.look_further;
    for (const auto& [k, v] : c.advanced) {
        const auto j = job.advanced.find(k);
        if (j == job.advanced.end() || j->second != v) o.advanced[k] = v;
        else o.advanced.erase(k);
    }
    for (const auto& [k, v] : before.advanced)
        if (!c.advanced.count(k) && !job.advanced.count(k)) o.advanced.erase(k);
    // The raft: for every part on it.
    if (!(c.raft == before.raft) || c.raft_preset.name != before.raft_preset.name) {
        const std::vector<RaftGroup> rafts = chosenRafts(*doc_, s.setup());
        std::vector<int> on = {id};
        if (const RaftGroup* g = raftWith(rafts, id)) on = g->parts;
        for (const int p : on) {
            s.own[p].raft = c.raft;
            s.own[p].raft_preset = c.raft_preset;
        }
    }
    tidyOwn(s);
}

void App::useJobValues(int part) {
    if (!doc_ || doc_->partIndex(part) < 0) return;
    doc_->supports.own.erase(part);
    const JobLift job = doc_->jobLift();
    doc_->editParts([&](PartsEdit& e) {
        if (PartState* s = e.find(part)) {
            s->placement.elevation = job.elevation;
            s->placement.on_plate = job.on_plate;
        }
    });
}

void App::shareRaft(int part, int with) {
    if (!doc_) return;
    SupportState& s = doc_->supports;
    const std::vector<RaftGroup> rafts = chosenRafts(*doc_, s.setup());
    const RaftGroup* a = raftWith(rafts, part);
    const RaftGroup* b = raftWith(rafts, with);
    if (!a || !b || a == b) return;
    // The parts moved take the raft they join: its settings.
    for (const int p : a->parts) {
        s.own[p].raft = b->spec;
        s.own[p].raft_preset.name = b->preset;
    }
    std::vector<int> both = b->parts;
    both.insert(both.end(), a->parts.begin(), a->parts.end());
    std::sort(both.begin(), both.end(), [&](int x, int y) { return doc_->partIndex(x) < doc_->partIndex(y); });
    std::erase_if(s.shared, [&](const std::vector<int>& ids) {
        for (const int id : ids)
            if (std::find(both.begin(), both.end(), id) != both.end()) return true;
        return false;
    });
    s.shared.push_back(std::move(both));
    tidyOwn(s);
}

void App::separateRaft(int part) {
    if (!doc_) return;
    SupportState& s = doc_->supports;
    const std::vector<RaftGroup> rafts = chosenRafts(*doc_, s.setup());
    const RaftGroup* g = raftWith(rafts, part);
    if (!g) return;
    const std::vector<int> ids = g->parts;
    std::erase_if(s.shared, [&](const std::vector<int>& list) {
        for (const int id : list)
            if (std::find(ids.begin(), ids.end(), id) != ids.end()) return true;
        return false;
    });
}

void App::leaveRaft(int part) {
    if (!doc_) return;
    SupportState& s = doc_->supports;
    for (std::vector<int>& ids : s.shared) std::erase(ids, part);
    tidyOwn(s);
}

bool App::supportsSectionOpen(int section) const {
    return section >= 0 && section < static_cast<int>(supports_sections_.size()) &&
           supports_sections_[static_cast<std::size_t>(section)];
}

void App::setSupportsSectionOpen(int section, bool open) {
    if (section >= 0 && section < static_cast<int>(supports_sections_.size()))
        supports_sections_[static_cast<std::size_t>(section)] = open;
}

namespace {
// A slider stop (whole mm) or a lift of your own, to 0.1 mm.
double liftStop(double mm) { return std::clamp(std::round(mm * 10) / 10, kMinLift, kMaxLift); }
fruit::Placement withLift(fruit::Placement p, double mm) {
    p.elevation = liftStop(mm);
    return p;
}
// All parts: the job's lift, and every part in `followers` with it.
void liftAll(PartsEdit& e, const std::vector<int>& followers, double mm) {
    for (const int id : followers)
        if (PartState* s = e.find(id)) s->placement.elevation = liftStop(mm);
    e.job.elevation = liftStop(mm);
}
}  // namespace

void App::setLift(double mm) {
    if (!doc_) return;
    if (supportsForPart()) {
        doc_->edit(withLift(doc_->placement(), mm));
        return;
    }
    std::vector<int> followers;
    for (const Part& p : doc_->parts())
        if (p.placement().elevation == doc_->jobLift().elevation) followers.push_back(p.id());
    doc_->editParts([&](PartsEdit& e) { liftAll(e, followers, mm); });
}

void App::beginLift() {
    if (!doc_ || placing()) return;
    lift_followers_.clear();
    for (const Part& p : doc_->parts())
        if (p.placement().elevation == doc_->jobLift().elevation) lift_followers_.push_back(p.id());
    doc_->beginDrag();
    lifting_ = lift_held_ = placing();
}

void App::previewLift(double mm) {
    if (!lifting_ || !placing()) return;
    lift_held_ = true;
    if (supportsForPart()) doc_->preview(withLift(doc_->placement(), mm));
    else doc_->previewParts([&](PartsEdit& e) { liftAll(e, lift_followers_, mm); });
}

void App::endLift() {
    if (lifting_) endPlacing();
}

// ---- How many tips each stop of How many would give ----

namespace {
const char* const kTipCountJob = "Counting tips";
}

std::optional<App::TipCountKey> App::tipCountKey() const {
    if (!doc_ || screen_ != Screen::Job || step_ != Step::Supports || tip_editing_ || !doc_->fits()) return std::nullopt;
    return TipCountKey{doc_->revision(), doc_->supportSettings(), centred(doc_->supports.setup()), doc_->supports.edits};
}

std::optional<TipCounts> App::tipCountsByStop() const {
    const auto key = tipCountKey();
    if (!key || !tip_counts_for_ || !(*tip_counts_for_ == *key)) return std::nullopt;
    if (supportsForPart()) {
        const auto it = tip_counts_.find(doc_->selectedId());
        return it != tip_counts_.end() ? std::optional<TipCounts>(it->second) : std::nullopt;
    }
    return jobTipCounts(tip_counts_, doc_->supports.setup());
}

bool App::countingTips() const { return jobs_.busy() && jobs_.progress().name == kTipCountJob; }

void App::finishTipCounts() {
    jobs_.wait();  // whatever is running, and any check set aside that is still stopping
    startTipCounts();
    if (countingTips()) jobs_.wait();
}

void App::startTipCounts() {
    const auto key = tipCountKey();
    const bool due = key && !(tip_counts_for_ && *tip_counts_for_ == *key);
    if (countingTips()) {
        // One being made for a job that has changed since, or with the Supports step left: it stops.
        if (!due || !(tip_counts_tried_ && *tip_counts_tried_ == *key)) jobs_.cancel();
        return;
    }
    if (!due || (tip_counts_tried_ && *tip_counts_tried_ == *key)) return;
    if (jobs_.busy() || jobs_.stopping()) return;  // the work running now comes first; one at a time in the background
    tip_counts_tried_ = key;
    const int generation = ++tip_counts_generation_;
    auto snap = std::make_shared<const Document>(*doc_);
    auto out = std::make_shared<std::map<int, TipCounts>>();
    auto plans = std::make_shared<std::map<int, std::array<SupportPlan, kQuickStops>>>();
    // The plans are kept for making supports at another stop; the ones made
    // ahead for this job, at each part's stop, are not planned again.
    SupportInputs inputs = supportInputs();
    inputs.setup = centred(inputs.setup);
    std::shared_ptr<const JobPlan> known;
    const SupportSetup setup = doc_->supports.setup();
    if (ahead_ && ahead_for_) {
        SupportInputs made = *ahead_for_;
        made.setup = centred(made.setup);
        if (made == inputs && ahead_for_->setup == setup) known = std::make_shared<const JobPlan>(planOf(*ahead_));
    }
    std::weak_ptr<Document> target = doc_;
    // It gives way: making the supports, or anything else, doesn't wait for it.
    jobs_.startGivingWay(
        kTipCountJob,
        [snap, out, plans, known, setup, cache = plan_cache_](const fruit::JobControl& ctl) {
            *out = partTipCounts(*snap, setup, snap->visibleInPrinter(), ctl, snap->supports.edits, known.get(),
                                 plans.get(), cache.get());
        },
        [this, target, out, plans, inputs, key, generation](std::exception_ptr err) {
            if (!target.lock()) return;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                    if (generation == tip_counts_generation_) tip_counts_tried_.reset();  // counted again when wanted
                } catch (const std::exception& e) {
                    log::info(std::string("tip counts: ") + e.what());
                }
                return;
            }
            tip_counts_ = *out;
            tip_counts_for_ = key;
            tip_plans_ = std::move(*plans);
            tip_plans_for_ = inputs;
        });
}

void App::setHeightCorrection(double mm) {
    // The job's own print setting (a script's; people set it with the resin).
    if (doc_) doc_->print.settings.height_correction = std::clamp(std::round(mm * 100) / 100, 0.0, fruit::kMaxHeightCorrection);
}

void App::resetQuickSupport() {
    if (!doc_) return;
    if (supportsForPart()) {  // the part back to All parts' values
        useJobValues(doc_->selectedId());
        return;
    }
    SupportChoices c = doc_->supports.choices;
    resetQuick(c);
    setJobChoices(c);
    // The job's lift and raft, and every part that has them.
    const JobLift was = doc_->jobLift();
    doc_->editParts([&](PartsEdit& e) {
        for (PartState& s : e.parts()) {
            if (s.placement.on_plate == was.on_plate) s.placement.on_plate = false;
            if (s.placement.elevation == was.elevation) s.placement.elevation = fruit::Placement{}.elevation;
        }
        e.job = JobLift{};
    });
}

void App::setAdvanced(const std::string& key, double value) {
    if (!doc_) return;
    if (supportsForPart()) {
        // The part's own value, unless it is what the part would have from the job.
        const int id = doc_->selectedId();
        SupportState& st = doc_->supports;
        for (const AdvancedSetting& s : advancedSettings())
            for (const AdvancedField& f : s.fields) {
                if (key != f.key) continue;
                const double v = std::clamp(value, f.lo, f.hi);
                PartChoices& o = st.own[id];
                if (key == kUsualTipKey) {
                    o.usual_tip = static_cast<int>(std::lround(v));
                } else {
                    SupportSetup without = st.setup();
                    without.own[id].advanced.erase(key);
                    const SupportChoices from_job = without.forPart(id);
                    const double job = f.get(supportConfig(doc_->placement(), from_job), treeConfig(from_job));
                    if (std::abs(v - job) < 1e-9) o.advanced.erase(key);
                    else o.advanced[key] = v;
                }
                tidyOwn(st);
                return;
            }
        log::error("unknown support setting " + key);
        return;
    }
    SupportChoices c = doc_->supports.choices;
    for (const AdvancedSetting& s : advancedSettings())
        for (const AdvancedField& f : s.fields) {
            if (key != f.key) continue;
            const double v = std::clamp(value, f.lo, f.hi);
            if (key == kUsualTipKey) {
                c.usual_tip = static_cast<int>(std::lround(v));
            } else {
                // The job's own value (FruitSlicer's, with its resin's measured
                // ones) is not stored, so the row reads as it did before.
                SupportChoices none;
                none.resin = c.resin;
                none.profile = c.profile;
                none.usual_tip = c.usual_tip;  // the quick controls' values are part of what the row reads as
                none.how_many = c.how_many;
                none.look_further = c.look_further;
                none.hold = c.hold;
                const double own = f.get(supportConfig(doc_->placement(), none), treeConfig(none));
                if (std::abs(v - own) < 1e-9) c.advanced.erase(key);
                else c.advanced[key] = v;
            }
            advanced_ = c.advanced;
            setJobChoices(c);
            return;
        }
    log::error("unknown support setting " + key);
}

void App::resetAdvanced() {
    if (!doc_) return;
    if (supportsForPart()) {  // the part's own Advanced values go: it has the job's
        if (auto it = doc_->supports.own.find(doc_->selectedId()); it != doc_->supports.own.end()) {
            it->second.advanced.clear();
            it->second.usual_tip.reset();
            tidyOwn(doc_->supports);
        }
        return;
    }
    advanced_.clear();
    SupportChoices c = doc_->supports.choices;
    c.advanced.clear();
    c.usual_tip = usualTipFor(c.profile);  // the resin's measured one, if it has one
    setJobChoices(c);
}

// ---- The Raft page ----

std::string App::raftPresetsFile() const { return (std::filesystem::path(dataFolder()) / "rafts.json").string(); }

void App::saveRaftPresetsFile() {
    try {
        saveRaftPresets(raftPresetsFile(), raft_presets_);
    } catch (const std::exception& e) {
        log::error("raft presets: " + std::string(e.what()));
    }
}

void App::showRaft(bool show) {
    raft_open_ = show && doc_;
    if (raft_open_) advanced_open_ = false;
    raft_prompt_.reset();
}

void App::showSlicing(bool show, bool used) {
    slicing_open_ = show && doc_;
    slicing_used_ = slicing_open_ && used;
    if (slicing_open_) {
        advanced_open_ = raft_open_ = layer_height_open_ = false;
        raft_prompt_.reset();
    }
}

void App::slice() {
    if (!doc_) return;
    if (prefs_.settings_before_slice && !slicing_open_) showSlicing(true);
    else sliceNow();
}

void App::sliceNow() {
    slicing_open_ = layer_height_open_ = false;
    goToStep(Step::Layers);
}

void App::setSettingsBeforeSlice(bool on) {
    Preferences p = prefs_;
    p.settings_before_slice = on;
    setPreferences(p);
}

const PrintSettings* App::cutWith() const {
    return doc_ && doc_->layers.result ? &doc_->layers.cut_with : nullptr;
}

const Resin* App::jobResin() const {
    if (!doc_) return nullptr;
    const std::string name = doc_->supports.choices.resin.empty() ? std::string("My resin") : doc_->supports.choices.resin;
    for (const Resin& r : resins_)
        if (r.name == name) return &r;
    return nullptr;
}

void App::showLayerHeight(bool show) {
    layer_height_open_ = show && doc_;
    if (layer_height_open_) {
        slicing_open_ = advanced_open_ = raft_open_ = false;
        layer_height_pick_ = printLayerHeight(*doc_);
    } else {
        slicing_open_ = static_cast<bool>(doc_);  // back to the slicing settings
        slicing_used_ = false;
    }
}

const PrintShape& App::printShapeNow() {
    const void* sup = doc_ && doc_->supports.result ? doc_->supports.result.get() : nullptr;
    if (doc_ && (print_shape_doc_ != doc_.get() || print_shape_revision_ != doc_->revision() || print_shape_supports_ != sup)) {
        fruit::BBox3 b = doc_->placed().bbox();
        if (sup && !doc_->supports.result->mesh.vertices.empty()) b.extend(doc_->supports.result->mesh.bbox());
        print_shape_ = printShape(doc_->placed(), b.max.z);
        print_shape_doc_ = doc_.get();
        print_shape_revision_ = doc_->revision();
        print_shape_supports_ = sup;
    }
    return print_shape_;
}

void App::useLayerHeight(double h, bool remake_supports) {
    if (!doc_ || !(h > 0)) return;
    const std::vector<TestedLight> tested = testedLight(doc_->print.settings, jobResin());
    doc_->print.settings = withLayerHeight(doc_->print.settings, h, lightAt(tested, h));
    layer_height_pick_ = h;
    showLayerHeight(false);  // back to the slicing settings
    if (remake_supports) {
        slicing_open_ = false;
        supportsNow();
    }
}

void App::addTestedLight(double h, double exposure, const std::string& note) {
    const Resin* now = jobResin();
    if (!now || !(h > 0) || !(exposure > 0)) return;
    Resin r = *now;
    h = std::round(h * 1000) / 1000;
    exposure = std::round(exposure * 100) / 100;
    std::erase_if(r.tested_light, [&](const TestedLight& t) { return std::abs(t.layer_height - h) < 1e-6; });
    r.tested_light.push_back({h, exposure, note});
    std::sort(r.tested_light.begin(), r.tested_light.end(),
              [](const TestedLight& a, const TestedLight& b) { return a.layer_height < b.layer_height; });
    storeResin(r);
}

void App::removeTestedLight(double h) {
    const Resin* now = jobResin();
    if (!now) return;
    Resin r = *now;
    std::erase_if(r.tested_light, [&](const TestedLight& t) { return std::abs(t.layer_height - h) < 1e-6; });
    storeResin(r);
}

void App::thickenRaftFor(double h) {
    if (!doc_) return;
    const std::vector<TestedLight> tested = testedLight(doc_->print.settings, jobResin());
    const HeightChoice c = heightChoice(*doc_, printShapeNow(), tested, h);
    fruit::RaftSpec s = supportChoicesShown().raft;
    s.thickness = std::max(s.thickness, std::ceil(c.long_mm * 10 - 1e-6) / 10);
    showRaft(true);
    editRaft(s);  // a built-in preset asks for the name of a copy of your own
}

void App::useRaftPreset(const std::string& name) {
    const fruit::RaftSpec* r = presetSpec(name, raft_presets_);
    if (!doc_ || !r) return;
    SupportChoices c = supportChoicesShown();
    c.raft = *r;
    c.raft_preset.name = name;
    setSupportChoices(c);
}

void App::editRaft(const fruit::RaftSpec& s) {
    if (!doc_ || raft_prompt_) return;
    SupportChoices c = supportChoicesShown();
    if (s == c.raft) return;
    const std::string name = c.raft_preset.name;
    if (isBuiltInPreset(name)) {
        // Built-in presets never change: the change waits for the name of a copy of your own.
        RaftNamePrompt p;
        p.kind = RaftNamePrompt::Kind::SaveChange;
        p.of = name;
        p.spec = s;
        p.change = raftChange(c.raft, s);
        p.name = copyName(name, raft_presets_);
        raft_prompt_ = std::move(p);
        return;
    }
    c.raft = s;
    setSupportChoices(c);
    if (OwnRaftPreset* o = raft_presets_.find(name)) {  // yours: the change is saved in it as you make it
        o->spec = s;
        saveRaftPresetsFile();
    }
}

void App::askRaftCopy(const std::string& of) {
    RaftNamePrompt p;
    p.kind = RaftNamePrompt::Kind::Copy;
    p.of = of;
    if (const fruit::RaftSpec* r = presetSpec(of, raft_presets_)) p.spec = *r;
    else if (doc_) p.spec = supportChoicesShown().raft;
    p.name = copyName(of.empty() ? std::string("this job's raft") : of, raft_presets_);
    raft_prompt_ = std::move(p);
}

void App::askRaftRename(const std::string& name) {
    const OwnRaftPreset* o = raft_presets_.find(name);
    if (!o) return;
    RaftNamePrompt p;
    p.kind = RaftNamePrompt::Kind::Rename;
    p.of = name;
    p.spec = o->spec;
    p.name = name;
    raft_prompt_ = std::move(p);
}

namespace {
std::string trimmed(const std::string& s) {
    const auto a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
}  // namespace

std::string App::raftPromptProblem() const {
    if (!raft_prompt_) return "";
    const RaftNamePrompt& p = *raft_prompt_;
    return nameProblem(trimmed(p.name), raft_presets_, p.kind == RaftNamePrompt::Kind::Rename ? p.of : "");
}

bool App::finishRaftPrompt() {
    if (!raft_prompt_ || !raftPromptProblem().empty()) return false;
    const RaftNamePrompt p = *raft_prompt_;
    const std::string name = trimmed(p.name);
    if (p.kind == RaftNamePrompt::Kind::Rename) {
        if (OwnRaftPreset* o = raft_presets_.find(p.of)) o->name = name;
        if (raft_presets_.new_jobs == p.of) raft_presets_.new_jobs = name;
        if (doc_) {  // the job's and the parts' rafts on it keep it, by its new name
            if (doc_->supports.choices.raft_preset.name == p.of) doc_->supports.choices.raft_preset.name = name;
            for (auto& [id, o] : doc_->supports.own)
                if (o.raft && o.raft_preset.name == p.of) o.raft_preset.name = name;
        }
    } else {
        std::string from = presetOrigin(p.of, raft_presets_);
        if (from.empty()) from = fruit::kDefaultRaftPreset;
        raft_presets_.own.push_back({name, from, p.spec});
        if (p.new_jobs) raft_presets_.new_jobs = name;
        if (doc_) {  // the job (or the part's raft) takes the copy
            SupportChoices c = supportChoicesShown();
            c.raft = p.spec;
            c.raft_preset.name = name;
            setSupportChoices(c);
        }
    }
    saveRaftPresetsFile();
    raft_prompt_.reset();
    return true;
}

void App::cancelRaftPrompt() { raft_prompt_.reset(); }

void App::deleteRaftPreset(const std::string& name) {
    auto& own = raft_presets_.own;
    const auto it = std::find_if(own.begin(), own.end(), [&](const OwnRaftPreset& o) { return o.name == name; });
    if (it == own.end()) return;
    own.erase(it);
    if (raft_presets_.new_jobs == name) raft_presets_.new_jobs = fruit::kDefaultRaftPreset;
    // A job on it keeps its raft, as its own.
    if (doc_) {
        if (doc_->supports.choices.raft_preset.name == name) doc_->supports.choices.raft_preset.name.clear();
        for (auto& [id, o] : doc_->supports.own)
            if (o.raft && o.raft_preset.name == name) o.raft_preset.name.clear();
    }
    saveRaftPresetsFile();
}

void App::setNewJobsRaft(const std::string& name) {
    if (!presetSpec(name, raft_presets_) || raft_presets_.new_jobs == name) return;
    raft_presets_.new_jobs = name;
    saveRaftPresetsFile();
}

unsigned App::raftPictureTexture(const JobPicture& p) {
    Renderer::freeTexture(raft_picture_);
    raft_picture_ = p.empty() ? 0u : renderer_.uploadRgba(p.w, p.h, p.rgba);
    return raft_picture_;
}

std::size_t App::raftShown() const {
    const std::shared_ptr<const SupportResult> r = doc_ ? doc_->supports.result : nullptr;
    if (!r) return 0;
    if (supportsForPart())
        if (const SupportResult::PartMade* pm = r->partMade(doc_->selectedId()); pm && pm->raft >= 0)
            return static_cast<std::size_t>(pm->raft);
    for (std::size_t g = 0; g < r->rafts.size(); ++g) {
        const auto it = r->setup.own.find(r->rafts[g].parts.front());
        if (it == r->setup.own.end() || !it->second.raft) return g;
    }
    return 0;
}

const App::RaftPreview& App::raftPreview(const fruit::RaftSpec& s, double min_thick, int w, int h, bool* current) {
    const std::shared_ptr<const SupportResult> r = doc_ ? doc_->supports.result : nullptr;
    const std::size_t raft = raftShown();
    const RaftPreviewKey key{r, raft, s, min_thick, w, h};
    if (current) *current = key == raft_preview_key_;
    if (!r || raft >= r->rafts.size() || r->rafts[raft].top <= 0 || w <= 0 || h <= 0) {
        if (current) *current = true;
        static const RaftPreview none;
        return none;
    }
    if (key == raft_preview_key_ || key == raft_preview_asked_) return raft_preview_;
    raft_preview_asked_ = key;
    auto take = [this, key](RaftPreviewPicture& p) {
        raft_preview_.shape = std::move(p.shape);
        raft_preview_.height = p.height;
        raft_preview_.have = !raft_preview_.shape.trunks.empty();
        raft_preview_.tex = raftPictureTexture(p.picture);
        raft_preview_key_ = key;
    };
    if (opts_.deterministic) {  // a scripted picture shows the preview as it is, every time
        RaftPreviewPicture p = drawRaftPreview(raftTreeOf(*r, raft), r->rafts[raft].tree_cfg, s, min_thick, w, h);
        take(p);
        if (current) *current = true;
        return raft_preview_;
    }
    auto out = std::make_shared<RaftPreviewPicture>();
    raft_jobs_.startGivingWay(
        "Drawing the raft",
        [out, r, raft, s, min_thick, w, h](const fruit::JobControl&) {
            *out = drawRaftPreview(raftTreeOf(*r, raft), r->rafts[raft].tree_cfg, s, min_thick, w, h);
        },
        [this, out, take, key](std::exception_ptr e) {
            if (!e && raft_preview_asked_ == key) take(*out);  // an older one, overtaken, is dropped
        });
    return raft_preview_;
}

void App::applyRaft() {
    raft_open_ = false;
    slicing_open_ = layer_height_open_ = false;
    raft_prompt_.reset();
    if (doc_ && !doc_->supports.fresh(doc_->revision(), doc_->supportSettings())) generateSupports();
}

void App::applyAdvanced() {
    advanced_open_ = false;
    raft_open_ = false;
    slicing_open_ = layer_height_open_ = false;
    if (doc_ && !doc_->supports.fresh(doc_->revision(), doc_->supportSettings())) generateSupports();
}

void App::editTips(bool on) {
    tip_editing_ = on && doc_ && doc_->supports.fresh(doc_->revision(), doc_->supportSettings());
    if (tip_editing_) {
        step_ = Step::Supports;
        advanced_open_ = false;
        raft_open_ = false;
        slicing_open_ = layer_height_open_ = false;
    }
    dragging_tip_ = -1;
    tip_undo_.clear();
    tip_redo_.clear();
}

void App::setTipEdits(std::vector<TipEdit> edits, std::optional<fruit::Vec3> select) {
    if (!doc_ || !doc_->supports.result || edits == doc_->supports.edits) return;
    tip_undo_.push_back(doc_->supports.edits);
    tip_redo_.clear();
    doc_->supports.edits = std::move(edits);
    // The zone picked is still one (edits are numbered by their place: one taken away shifts the rest).
    if (zone_picked_ >= static_cast<int>(doc_->supports.edits.size()) ||
        (zone_picked_ >= 0 && doc_->supports.edits[static_cast<std::size_t>(zone_picked_)].kind != TipEdit::Kind::Zone))
        zone_picked_ = -1;
    rebuildTips(select);
}

void App::undoTipEdit(int index) {
    if (!doc_) return;
    std::vector<TipEdit> edits = doc_->supports.edits;
    if (index < 0 || index >= static_cast<int>(edits.size())) return;
    edits.erase(edits.begin() + index);
    setTipEdits(std::move(edits));
}

void App::undoAllTipEdits() {
    if (doc_) setTipEdits({});
}

bool App::undoTipChange() {
    if (!doc_ || !doc_->supports.result || tip_undo_.empty()) return false;
    tip_redo_.push_back(std::move(doc_->supports.edits));
    doc_->supports.edits = std::move(tip_undo_.back());
    tip_undo_.pop_back();
    rebuildTips(std::nullopt);
    return true;
}

bool App::redoTipChange() {
    if (!doc_ || !doc_->supports.result || tip_redo_.empty()) return false;
    tip_undo_.push_back(std::move(doc_->supports.edits));
    doc_->supports.edits = std::move(tip_redo_.back());
    tip_redo_.pop_back();
    rebuildTips(std::nullopt);
    return true;
}

App::TipCacheKey App::tipCacheKey() const {
    TipCacheKey k;
    if (!doc_) return k;
    k.doc = doc_.get();
    k.revision = doc_->revision();
    k.settings = doc_->supportSettings();
    k.setup = doc_->supports.result ? doc_->supports.result->setup : doc_->supports.setup();  // what a rebuild uses
    k.bottom_layers = doc_->printer.bottom_layers;
    k.transition_layers = doc_->printer.transition_layers;
    k.bottom_light = bottomLightRatio(doc_->print.settings);
    k.held = modelInBottomLayers(*doc_);
    return k;
}

namespace {
const char* const kTipWarmJob = "Getting tips ready to edit";
}

bool App::warmingTipEdits() const { return jobs_.busy() && jobs_.progress().name == kTipWarmJob; }

void App::startTipEditWarm() {
    // Due: tips being edited, and nothing kept for the job as it is now. With edits
    // the plan no longer fits, the first edit plans the tips again: nothing to keep.
    const bool editing = doc_ && screen_ == Screen::Job && tip_editing_ && doc_->supports.result &&
                         planStillFits(doc_->supports.result->plan_edits, doc_->supports.edits);
    const std::optional<TipCacheKey> key = editing ? std::optional<TipCacheKey>(tipCacheKey()) : std::nullopt;
    const bool due = key && !(tip_cache_for_ && *tip_cache_for_ == *key);
    if (warmingTipEdits()) {
        // One for a job that has changed since, or with tip editing left: it stops.
        if (!due || tip_warm_tried_ != key) jobs_.cancel();
        return;
    }
    if (!due || tip_warm_tried_ == key) return;
    if (jobs_.busy() || jobs_.stopping()) return;  // the work running now comes first
    tip_warm_tried_ = key;
    const auto prev = doc_->supports.result;
    auto snap = std::make_shared<const Document>(*doc_);
    auto cache = std::make_shared<RebuildCache>();
    const std::vector<TipEdit> edits = doc_->supports.edits;
    std::weak_ptr<Document> target = doc_;
    jobs_.startGivingWay(
        kTipWarmJob,
        [snap, prev, edits, cache](const fruit::JobControl& ctl) {
            finishWithEdits(*snap, prev->setup, planOf(*prev), edits, ctl, cache.get());
        },
        [this, target, cache, key](std::exception_ptr err) {
            const auto d = target.lock();
            if (err && tip_warm_tried_ == key) tip_warm_tried_.reset();  // made again when wanted
            if (err || !d || d != doc_) return;
            // An edit made meanwhile may have kept its own already: either is for this job.
            if (!(tip_cache_for_ && *tip_cache_for_ == *key)) {
                tip_cache_ = cache;
                tip_cache_for_ = key;
            }
        });
}

void App::rebuildTips(std::optional<fruit::Vec3> select) {
    if (!doc_ || !doc_->supports.result) return;
    const auto prev = doc_->supports.result;
    auto snap = std::make_shared<const Document>(*doc_);
    auto out = std::make_shared<SupportResult>();
    const SupportSetup setup = prev->setup;
    const std::vector<TipEdit> edits = doc_->supports.edits;
    // Edits made since the tips were planned go on top: only the tree is built
    // again. Taking back one the planner worked around would leave its hole or
    // zone behind, so then the tips are planned again, around the rest.
    const bool replan = force_replan_ || !planStillFits(prev->plan_edits, edits);
    force_replan_ = false;
    const int rev = doc_->supports.result_revision;
    const std::int64_t settings = doc_->supports.result_settings;
    std::weak_ptr<Document> target = doc_;
    // What the last update kept, for the same job and settings: the parts
    // whose tips didn't change keep their supports, checks and meshes, and
    // the job its slots. Planned again, nothing is kept.
    const TipCacheKey key = tipCacheKey();
    std::shared_ptr<const RebuildCache> kept = !replan && tip_cache_for_ == key ? tip_cache_ : nullptr;
    auto cache = replan ? nullptr : std::make_shared<RebuildCache>();
    // While the supports for these edits are made from the plans: the
    // supports before the edit still count, and the tips the edit gives are
    // shown at once. Planned again, neither: those tips are not known yet.
    doc_->supports.making = replan ? std::nullopt : std::optional<std::vector<TipEdit>>(edits);
    if (replan) {
        pending_tips_.reset();
    } else {
        auto shown = std::make_shared<PendingTips>();
        shown->doc = doc_;
        shown->edits = edits;
        shown->tips = editedTips(*doc_, *prev, edits);
        pending_tips_ = std::move(shown);
    }
    reshowTips(select);
    jobs_.start(
        replan ? "Planning the tips again" : "Updating the tips",
        [snap, prev, out, setup, edits, replan, kept, cache](const fruit::JobControl& ctl) {
            if (replan) *out = generate(*snap, setup, snap->visibleInPrinter(), ctl, edits, true);
            else {
                if (kept) *cache = *kept;  // a copy: if this stops part way, what was kept stays as it was
                *out = finishWithEdits(*snap, setup, planOf(*prev), edits, ctl, cache.get());
            }
        },
        [this, target, out, rev, settings, select, key, cache, edits](std::exception_ptr err) {
            const auto d = target.lock();
            if (!d) return;
            // Kept for the next update (each kept one holds only what its tips and settings make).
            if (!err && d == doc_) {
                tip_cache_ = cache;
                tip_cache_for_ = cache ? std::optional<TipCacheKey>(key) : std::nullopt;
            }
            // The tip picked meanwhile (or the one this edit asked for), kept by where it is.
            std::optional<fruit::Vec3> picked = select;
            if (!picked && d == doc_) {
                const std::vector<fruit::SupportPoint>& was = shownTips();
                const int sel = d->supports.selected_tip;
                if (sel >= 0 && sel < static_cast<int>(was.size())) picked = was[static_cast<std::size_t>(sel)].pos;
            }
            // The tips shown for this edit go: the supports' own are shown again (a later edit's stay).
            const bool mine = pending_tips_ && pending_tips_->doc.lock() == d && pending_tips_->edits == edits;
            if (d->supports.making && *d->supports.making == edits) d->supports.making.reset();
            if (err) {
                if (mine && d == doc_) {
                    pending_tips_.reset();
                    reshowTips(picked);
                }
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't update the supports", e.what());
                }
                return;
            }
            SupportState& s = d->supports;
            s.result = std::make_shared<const SupportResult>(std::move(*out));
            s.result_revision = rev;
            s.result_settings = settings;
            if (mine) pending_tips_.reset();
            if (d == doc_) reshowTips(picked);
            else s.selected_tip = -1;
        });
}

const App::PendingTips* App::pendingTips() const {
    if (!pending_tips_ || !doc_ || pending_tips_->doc.lock() != doc_ || pending_tips_->edits != doc_->supports.edits)
        return nullptr;
    return pending_tips_.get();
}

const std::vector<fruit::SupportPoint>& App::shownTips() const {
    static const std::vector<fruit::SupportPoint> none;
    if (const PendingTips* p = pendingTips()) return p->tips.points;
    return doc_ && doc_->supports.result ? doc_->supports.result->points : none;
}

const SupportResult::PartMade* App::shownTipPart(int index) const {
    if (!doc_ || !doc_->supports.result || index < 0) return nullptr;
    const SupportResult& r = *doc_->supports.result;
    const auto i = static_cast<std::size_t>(index);
    if (const PendingTips* p = pendingTips()) return i < p->tips.parts.size() ? r.partMade(p->tips.parts[i]) : nullptr;
    return i < r.points.size() ? r.partOfTip(i) : nullptr;
}

void App::reshowTips(std::optional<fruit::Vec3> at) {
    ++shown_gen_;
    if (!doc_) return;
    // The tips are a new list: find the one to select by where it is.
    int& sel = doc_->supports.selected_tip;
    sel = -1;
    if (!at) return;
    const std::vector<fruit::SupportPoint>& tips = shownTips();
    for (std::size_t i = 0; i < tips.size(); ++i) {
        const fruit::Vec3 q = tips[i].pos;
        if (std::abs(q.x - at->x) + std::abs(q.y - at->y) + std::abs(q.z - at->z) < 1e-3) {
            sel = static_cast<int>(i);
            break;
        }
    }
}

void App::addTipAt(const fruit::Vec3& pos, const fruit::Vec3& normal) {
    if (!doc_) return;
    const int part = partAt(pos);
    const Part* on = doc_->findPart(part);
    if (!on) return;
    const fruit::Transform m = on->transform().inverse();  // kept on the part it is on
    TipEdit e;
    e.kind = TipEdit::Kind::Add;
    e.part = part;
    e.at = m.apply(pos);
    e.normal = m.applyLinear(normal);
    // FruitSlicer's own sizes (a resin profile may have measured fewer).
    e.diameter = fruit::SupportConfig{}.tip_classes[static_cast<std::size_t>(std::clamp(new_tip_class_, 0, 3))].diameter;
    std::vector<TipEdit> edits = doc_->supports.edits;
    edits.push_back(e);
    setTipEdits(std::move(edits), pos);  // the new tip is selected, for [ and ]
}

void App::addZoneAt(const fruit::Vec3& pos, const fruit::Vec3& normal) {
    if (!doc_) return;
    const int part = partAt(pos);
    const Part* on = doc_->findPart(part);
    if (!on) return;
    const fruit::Transform m = on->transform().inverse();  // kept on the part it is on
    TipEdit e;
    e.kind = TipEdit::Kind::Zone;
    e.part = part;
    e.at = m.apply(pos);
    e.normal = fruit::normalized(m.applyLinear(normal));  // the face it is drawn on
    e.radius = zone_across_ / 2;
    e.through = zone_through_;
    e.supports_too = zone_supports_too_;
    std::vector<TipEdit> edits = doc_->supports.edits;
    edits.push_back(e);
    setTipEdits(std::move(edits));
    zone_picked_ = static_cast<int>(doc_->supports.edits.size()) - 1;
}

void App::drawZones() {
    if (!doc_ || !doc_->supports.fresh(doc_->revision(), doc_->supportSettings())) return;
    editTips(true);
    if (tip_editing_) tip_tool_ = TipTool::Zone;
}

void App::changeZone(int edit, double across, bool through, bool supports_too) {
    if (!doc_ || edit < 0 || edit >= static_cast<int>(doc_->supports.edits.size())) return;
    std::vector<TipEdit> edits = doc_->supports.edits;
    TipEdit& e = edits[static_cast<std::size_t>(edit)];
    if (e.kind != TipEdit::Kind::Zone) return;
    e.radius = std::clamp(across, 1.0, 12.0) / 2;
    e.through = through;
    e.supports_too = supports_too;
    // An older zone has no face yet: on one now, the face at its middle.
    if (!through && fruit::norm(e.normal) == 0)
        if (const Part* on = doc_->findPart(e.part)) {
            const fruit::ClosestPoint c = pickTree().closest(on->transform().apply(e.at));
            if (c.face >= 0)
                e.normal = fruit::normalized(on->transform().inverse().applyLinear(
                    doc_->placed().faceNormal(static_cast<std::size_t>(c.face))));
        }
    setTipEdits(std::move(edits));
}

void App::deleteZone(int edit) {
    zone_picked_ = -1;
    undoTipEdit(edit);
}

void App::acceptZone(const AcceptedZone& zone) {
    if (!doc_) return;
    auto& list = doc_->supports.accepted_zones;
    if (std::find(list.begin(), list.end(), zone) == list.end()) list.push_back(zone);
}

void App::keepTipNear(const fruit::Vec3& where) {
    if (!doc_) return;
    const fruit::ClosestPoint c = pickTree().closest(where);
    if (c.face < 0) return;
    addTipAt(c.point, doc_->placed().faceNormal(static_cast<std::size_t>(c.face)));
}

void App::planAroundZones() {
    force_replan_ = true;
    rebuildTips(std::nullopt);
}

void App::moveTip(int index, const fruit::Vec3& to, const fruit::Vec3& normal) {
    const fruit::SupportPoint* p = shownTip(index);
    if (!p) return;
    std::vector<TipEdit> edits = doc_->supports.edits;
    if (recordMove(edits, *p, to, normal, doc_->frames(), partAt(p->pos))) setTipEdits(std::move(edits), to);
}

void App::deleteTip(int index) {
    const fruit::SupportPoint* p = shownTip(index);
    if (!p) return;
    std::vector<TipEdit> edits = doc_->supports.edits;
    if (recordDelete(edits, *p, doc_->frames(), partAt(p->pos))) setTipEdits(std::move(edits));
}

void App::resizeTip(int index, double diameter) {
    const fruit::SupportPoint* p = shownTip(index);
    if (!p) return;
    std::vector<TipEdit> edits = doc_->supports.edits;
    if (recordResize(edits, *p, diameter, doc_->frames(), partAt(p->pos))) setTipEdits(std::move(edits), p->pos);
}

void App::pinTip(int index) {
    const fruit::SupportPoint* p = shownTip(index);
    if (!p) return;
    std::vector<TipEdit> edits = doc_->supports.edits;
    if (recordPin(edits, *p, doc_->frames(), partAt(p->pos))) setTipEdits(std::move(edits), p->pos);
}

bool App::pickModel(const fruit::Vec3& origin, const fruit::Vec3& dir, fruit::Vec3* pos, fruit::Vec3* normal) {
    if (!doc_) return false;
    const auto hit = pickSurface(pickTree(), origin, dir);
    if (!hit) return false;
    *pos = hit->point;
    *normal = hit->normal;
    return true;
}

const fruit::SupportPoint* App::shownTip(int index) const {
    if (!doc_ || !doc_->supports.result) return nullptr;
    const std::vector<fruit::SupportPoint>& tips = shownTips();
    return index >= 0 && index < static_cast<int>(tips.size()) ? &tips[static_cast<std::size_t>(index)] : nullptr;
}

void App::selectTip(int index) {
    if (!doc_ || !doc_->supports.result) return;
    const int n = static_cast<int>(shownTips().size());
    doc_->supports.selected_tip = index >= 0 && index < n ? index : -1;
}

void App::focusOn(const fruit::Vec3& where) {
    const Camera before = camera_;
    camera_.frame({static_cast<float>(where.x), static_cast<float>(where.y), static_cast<float>(where.z)}, 12);
    view_set_ = false;
    glideFrom(before);
}

void App::showPatch() {
    if (!doc_) return;
    // The selected part's biggest patch, or the first patched part's.
    const Part* part = &doc_->part();
    for (const Part& p : doc_->parts())
        if (part->check().repair.patch_faces == 0 && p.check().repair.patch_faces > 0) part = &p;
    if (part->check().repair.patch_faces == 0) return;
    const fruit::RepairReport& r = part->check().repair;
    const fruit::Vec3 at = part->transform().apply(r.biggest_patch_at);
    const fruit::Vec3 facing = part->transform().applyLinear(r.biggest_patch_facing);
    const double across = r.biggest_patch_across * part->placement().scale;
    const Camera before = camera_;
    camera_.frame({static_cast<float>(at.x), static_cast<float>(at.y), static_cast<float>(at.z)},
                  static_cast<float>(std::max(5.0, 0.75 * across)));
    camera_.lookFrom({static_cast<float>(facing.x), static_cast<float>(facing.y), static_cast<float>(facing.z)});
    view_set_ = false;
    glideFrom(before);
}

namespace {

// A small octahedron per tip: cheap, and readable at any zoom.
void addMarker(fruit::TriangleMesh& m, const fruit::Vec3& c, double r) {
    const auto base = static_cast<int32_t>(m.vertices.size());
    const fruit::Vec3 d[6] = {{r, 0, 0}, {-r, 0, 0}, {0, r, 0}, {0, -r, 0}, {0, 0, r}, {0, 0, -r}};
    for (const auto& v : d) m.vertices.push_back(c + v);
    const int f[8][3] = {{0, 2, 4}, {2, 1, 4}, {1, 3, 4}, {3, 0, 4}, {2, 0, 5}, {1, 2, 5}, {3, 1, 5}, {0, 3, 5}};
    for (const auto& t : f) m.faces.push_back({base + t[0], base + t[1], base + t[2]});
}

// A zone as it lies on the model: a flat patch on the face it was drawn on (each point of its rim put on the model,
// and pulled in where the face ends or turns), or, for one that reaches through the part, a ball. `model` and
// `tree` are the placed model and its index.
void addZonePatch(fruit::TriangleMesh& m, fruit::CosmeticSpec::Exclusion z, bool ball, const fruit::TriangleMesh& model,
                  const fruit::AabbTree& tree) {
    using fruit::Vec3;
    if (ball) {
        fruit::appendSphere(m, z.center, z.radius, 24);
        return;
    }
    if (!z.face()) {  // a zone with no face of its own: the face at its middle
        const fruit::ClosestPoint c = tree.closest(z.center);
        if (c.face < 0) return;
        z.normal = model.faceNormal(static_cast<std::size_t>(c.face));
    }
    const Vec3 n = fruit::normalized(z.normal);
    const Vec3 a = fruit::normalized(std::abs(n.z) < 0.9 ? fruit::cross(n, Vec3{0, 0, 1}) : fruit::cross(n, Vec3{1, 0, 0}));
    const Vec3 b = fruit::cross(n, a);
    constexpr int kRim = 40;
    constexpr double kLift = 0.04;  // mm off the face, so it shows over it
    const auto centre = static_cast<int32_t>(m.vertices.size());
    m.vertices.push_back(z.center + n * kLift);
    for (int k = 0; k < kRim; ++k) {
        const double ang = 2 * 3.14159265358979323846 * k / kRim;
        const Vec3 dir = a * std::cos(ang) + b * std::sin(ang);
        Vec3 v = z.center + n * kLift;
        for (double f = 1.0; f >= 0.15; f -= 0.15) {
            const Vec3 q = z.center + dir * (z.radius * f);
            const fruit::ClosestPoint c = tree.closest(q);
            if (c.face < 0) continue;
            const Vec3 fn = model.faceNormal(static_cast<std::size_t>(c.face));
            if (fruit::distance(c.point, q) < 0.8 && fruit::inZone(z, c.point, fn)) {
                v = c.point + fn * kLift;
                break;
            }
        }
        m.vertices.push_back(v);
    }
    for (int k = 0; k < kRim; ++k)
        m.faces.push_back({centre, centre + 1 + k, centre + 1 + (k + 1) % kRim});
}

}  // namespace

namespace {

// `v` along axis 0 X, 1 Y, 2 Z.
double alongAxis(const fruit::Vec3& v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }

// The triangles covering `region` (non-zero) flat at height z, for a cap.
std::vector<float> flatTriangles(const fruit::Paths& region, double z) {
    std::vector<float> out;
    constexpr double kThick = 0.01;
    for (const fruit::ExPolygon& ex : fruit::toExPolygons(region)) {
        std::vector<std::vector<fruit::Vec2>> polys;
        auto add = [&](const fruit::Path& path) {
            std::vector<fruit::Vec2> v;
            for (const fruit::Point64& q : path) v.push_back(fruit::toVec(q));
            polys.push_back(std::move(v));
        };
        add(ex.contour);
        for (const fruit::Path& h : ex.holes) add(h);
        const fruit::ops::Solid slab = fruit::ops::extrude(polys, kThick);
        if (!slab.valid() || slab.empty()) continue;
        const fruit::TriangleMesh m = slab.toMesh();
        for (const fruit::Face& f : m.faces) {
            bool top = true;
            for (int k = 0; k < 3; ++k) top = top && m.vertices[static_cast<std::size_t>(f[static_cast<std::size_t>(k)])].z > kThick / 2;
            if (!top) continue;
            for (int k = 0; k < 3; ++k) {
                const fruit::Vec3& v = m.vertices[static_cast<std::size_t>(f[static_cast<std::size_t>(k)])];
                out.insert(out.end(), {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(z)});
            }
        }
    }
    return out;
}

}  // namespace

std::pair<double, double> App::hollowCutRange(int axis) const {
    if (!doc_) return {0, 0};
    const fruit::BBox3 b = doc_->placedBox();
    return {alongAxis(b.min, axis), alongAxis(b.max, axis)};
}

void App::setHollowCut(const HollowCut& c) {
    hollow_cut_ = c;
    const auto [lo, hi] = hollowCutRange(c.axis);
    // To a hundredth, as the field shows it, and never "-0.00".
    hollow_cut_.at = std::round(std::clamp(c.at, lo, hi) * 100) / 100 + 0.0;
    if (std::abs(hollow_cut_.at) < 0.005) hollow_cut_.at = 0;
    hollow_cut_doc_ = doc_.get();
}

double App::hollowCutAt(const HollowPlan& p, int i, int axis) const {
    const auto t = static_cast<std::size_t>(i);
    const fruit::Cavity& c = p.closed.cavities.at(t);
    if (axis == 2) return (c.first_layer + c.last_layer + 1) * p.layer_height / 2;  // half-way up it
    std::optional<fruit::PlacedHole> hole;
    if (doc_ && doc_->hollow.planFresh(doc_->revision()) && t < p.vent_preview.size()) hole = p.vent_preview[t];
    for (std::size_t k = 0; !hole && k < p.placed.size() && k < p.into_own.size(); ++k)
        if (p.into_own[k] == i) hole = p.placed[k];
    if (hole) return alongAxis((hole->from + hole->to) * 0.5, axis);
    return alongAxis(cavityLabelAt(p.closed, t, p.layer_height), axis);
}

void App::setHollowCutAxis(int axis) {
    if (!doc_) return;
    HollowCut c = hollow_cut_;
    c.axis = std::clamp(axis, 0, 2);
    const auto [lo, hi] = hollowCutRange(c.axis);
    c.at = (lo + hi) / 2;
    const HollowState& hs = doc_->hollow;
    const HollowPlan* p = hs.plan && hs.plan_revision == doc_->revision() ? hs.plan.get() : nullptr;
    if (p && hollow_selected_ >= 0 && static_cast<std::size_t>(hollow_selected_) < p->closed.cavities.size()) {
        c.at = hollowCutAt(*p, hollow_selected_, c.axis);
    } else if (p) {
        // Through the biggest hollow: the job's middle may miss it, with several parts.
        const fruit::HollowResult& cav = p->cavities();
        std::size_t biggest = cav.cavities.size();
        for (std::size_t i = 0; i < cav.cavities.size(); ++i)
            if (biggest == cav.cavities.size() || cav.cavities[i].volume > cav.cavities[biggest].volume) biggest = i;
        if (biggest < cav.cavities.size()) {
            const fruit::Cavity& k = cav.cavities[biggest];
            c.at = c.axis == 2 ? (k.first_layer + k.last_layer + 1) * p->layer_height / 2
                               : alongAxis(cavityLabelAt(cav, biggest, p->layer_height), c.axis);
        }
    }
    // The side away from the camera stays, so the cut faces it; for a height, what is below.
    const V3 eye = camera_.eye();
    c.keep_above = c.axis == 2 ? false : (c.axis == 0 ? eye.x : eye.y) < c.at;
    setHollowCut(c);
}

fruit::Vec3 App::ontoCut(const fruit::Vec3& p) const {
    if (!cut_for_) return p;
    const double d = fruit::dot(cut_normal_, p - cut_mid_);
    return d > 0 ? p - cut_normal_ * d : p;
}

void App::syncCut() {
    std::shared_ptr<const HollowPlan> plan;
    // Not while holes are placed by hand: a click must land on what is seen.
    if (doc_ && screen_ == Screen::Job && step_ == Step::Orient && orient_view_ == OrientView::Hollow && cut_away_ &&
        doc_->hollow.choices.auto_holes && doc_->hollow.plan && doc_->hollow.plan_revision == doc_->revision())
        plan = doc_->hollow.plan;
    if (!plan) {
        renderer_.clearCut();
        cut_for_.reset();
        return;
    }
    // Set up once for a job: facing the camera as it is then. After that it
    // is only ever moved by hand, or to a hollow chosen.
    if (hollow_cut_doc_ != doc_.get()) setHollowCutAxis(std::abs(camera_.eye().x - doc_->placedBox().center().x) >
                                                                std::abs(camera_.eye().y - doc_->placedBox().center().y)
                                                            ? 0
                                                            : 1);
    const HollowCut& c = hollow_cut_;
    if (plan != cut_for_ || !(c == cut_built_)) {
        cut_for_ = plan;
        cut_built_ = c;
        const fruit::BBox3 job = doc_->placedBox();
        const fruit::Vec3 centre = job.center();
        const fruit::Vec3 e = c.axis == 0 ? fruit::Vec3{1, 0, 0} : c.axis == 1 ? fruit::Vec3{0, 1, 0} : fruit::Vec3{0, 0, 1};
        cut_normal_ = c.keep_above ? e * -1.0 : e;
        cut_mid_ = c.axis == 0 ? fruit::Vec3{c.at, centre.y, centre.z}
                   : c.axis == 1 ? fruit::Vec3{centre.x, c.at, centre.z}
                                 : fruit::Vec3{centre.x, centre.y, c.at};
        const double rim = std::clamp(0.004 * fruit::norm(job.max - job.min), 0.1, 0.6);
        Renderer::CapGroup dark{0x0E1014, {}}, prints{0xAEB6C4, {}}, edge{0xF2B84B, {}}, hollow{0x2A2412, {}};
        if (c.axis < 2) {
            // Upright: layer by layer, the bands where each crosses the cut.
            const fruit::Vec2 at = cut_mid_.xy();
            const fruit::Vec2 along = c.axis == 0 ? fruit::Vec2{0, 1} : fruit::Vec2{1, 0};
            const HollowSection s = hollowSection(*plan, at, along);
            auto quads = [&](std::vector<float>& to, const std::vector<SectionBand>& bands, double grow) {
                to.reserve(bands.size() * 18);
                for (const SectionBand& band : bands) {
                    const fruit::Vec2 a = at + along * (band.t0 - grow), b = at + along * (band.t1 + grow);
                    const float z0 = static_cast<float>(band.layer * s.layer_height - grow);
                    const float z1 = static_cast<float>((band.layer + 1) * s.layer_height + grow);
                    const float ax = static_cast<float>(a.x), ay = static_cast<float>(a.y);
                    const float bx = static_cast<float>(b.x), by = static_cast<float>(b.y);
                    to.insert(to.end(), {ax, ay, z0, bx, by, z0, bx, by, z1, ax, ay, z0, bx, by, z1, ax, ay, z1});
                }
            };
            quads(dark.triangles, s.outline, 0);
            quads(prints.triangles, s.prints, 0);
            quads(edge.triangles, s.hollow, rim);
            quads(hollow.triangles, s.hollow, 0);
        } else if (plan->solid && plan->layers && plan->layer_height > 0 && c.at >= 0) {
            // Level: the layer at that height, flat.
            const auto L = static_cast<std::size_t>(c.at / plan->layer_height);
            if (L < plan->solid->size() && L < plan->layers->size()) {
                fruit::Paths whole = plan->solid->slices[L];
                if (L < plan->closed.interior.size())
                    whole.insert(whole.end(), plan->closed.interior[L].begin(), plan->closed.interior[L].end());
                const fruit::HollowResult& cav = plan->cavities();
                const fruit::Paths inside = !plan->filling() && L < cav.interior.size() ? cav.interior[L] : fruit::Paths{};
                dark.triangles = flatTriangles(fruit::unionNonZero(whole), c.at);
                prints.triangles = flatTriangles(plan->layers->slices[L], c.at);
                if (!inside.empty()) {
                    edge.triangles = flatTriangles(fruit::offset(inside, rim), c.at);
                    hollow.triangles = flatTriangles(inside, c.at);
                }
            }
        }
        // Holes show through the dark of the whole; what prints over it;
        // then the hollows, with a rim.
        cut_cap_ = {std::move(dark), std::move(prints), std::move(edge), std::move(hollow)};
        ++cut_key_;
    }
    // Kept: where dot(normal, p - mid) <= 0.
    const float plane[4] = {static_cast<float>(-cut_normal_.x), static_cast<float>(-cut_normal_.y),
                            static_cast<float>(-cut_normal_.z), static_cast<float>(fruit::dot(cut_normal_, cut_mid_))};
    renderer_.setCut(plane, cut_cap_, cut_key_);
}

namespace {

// A closed tube of radius r from a to b, in `m`.
void appendTube(fruit::TriangleMesh& m, const fruit::Vec3& a, const fruit::Vec3& b, double r) {
    if (fruit::norm(b - a) < 1e-9 || r <= 0) return;
    constexpr int kSides = 24;
    const fruit::Vec3 axis = fruit::normalized(b - a);
    const fruit::Vec3 any = std::abs(axis.z) < 0.9 ? fruit::Vec3{0, 0, 1} : fruit::Vec3{1, 0, 0};
    const fruit::Vec3 u = fruit::normalized(fruit::cross(axis, any)), v = fruit::cross(axis, u);
    const auto base = static_cast<std::int32_t>(m.vertices.size());
    for (int k = 0; k < kSides; ++k) {
        const double th = 2 * 3.14159265358979 * k / kSides;
        const fruit::Vec3 off = (u * std::cos(th) + v * std::sin(th)) * r;
        m.vertices.push_back(a + off);
        m.vertices.push_back(b + off);
    }
    m.vertices.push_back(a);
    m.vertices.push_back(b);
    const std::int32_t ca = base + 2 * kSides, cb = ca + 1;
    for (int k = 0; k < kSides; ++k) {
        const std::int32_t a0 = base + 2 * k, b0 = a0 + 1, a1 = base + 2 * ((k + 1) % kSides), b1 = a1 + 1;
        m.faces.push_back({a0, a1, b1});
        m.faces.push_back({a0, b1, b0});
        m.faces.push_back({ca, a1, a0});
        m.faces.push_back({cb, b0, b1});
    }
}

unsigned mixRgb(unsigned a, unsigned b, double t) {
    auto ch = [&](int s) {
        const double x = ((a >> s) & 0xFF) * (1 - t) + ((b >> s) & 0xFF) * t;
        return static_cast<unsigned>(std::lround(std::clamp(x, 0.0, 255.0))) << s;
    };
    return ch(16) | ch(8) | ch(0);
}

// The Hollow screen's keys for its extras, apart from the supports' (scene_key_).
int hollow_key = 1 << 30;

}  // namespace

void App::syncHollowScene() {
    const HollowState& hs = doc_->hollow;
    const std::shared_ptr<const HollowPlan> plan =
        hs.plan && hs.plan_revision == doc_->revision() ? hs.plan : std::shared_ptr<const HollowPlan>{};
    if (!plan) {
        renderer_.clearExtras();
        hollow_scene_for_.reset();
        return;
    }
    const HollowPlan& p = *plan;
    const std::size_t n = p.closed.cavities.size();
    const int sel = hollow_selected_ >= 0 && static_cast<std::size_t>(hollow_selected_) < n ? hollow_selected_ : -1;
    const bool fresh = hs.planFresh(doc_->revision());
    // The vent suggested for the cup chosen, until it is added.
    const int vent = fresh && sel >= 0 && static_cast<std::size_t>(sel) < p.vent_preview.size() &&
                             p.vent_preview[static_cast<std::size_t>(sel)]
                         ? sel
                         : -1;
    if (hollow_scene_for_ != plan || hollow_scene_vent_ != vent) {
        hollow_scene_for_ = plan;
        hollow_scene_vent_ = vent;
        hollow_hole_meshes_.assign(3, {});
        for (std::size_t k = 0; k < p.placed.size(); ++k) {
            const fruit::PlacedHole& h = p.placed[k];
            appendTube(hollow_hole_meshes_[h.cavity >= 0 ? 0 : 1], h.from, h.to, h.radius);
        }
        if (vent >= 0) {
            const fruit::PlacedHole& h = *p.vent_preview[static_cast<std::size_t>(vent)];
            appendTube(hollow_hole_meshes_[2], h.from, h.to, h.radius);
        }
        ++hollow_key;
    }
    std::vector<const fruit::TriangleMesh*> meshes;
    for (std::size_t i = 0; i < n; ++i) meshes.push_back(i < p.paint.size() ? &p.paint[i] : nullptr);
    for (std::size_t i = 0; i < n; ++i) meshes.push_back(i < p.opening.size() ? &p.opening[i] : nullptr);
    for (const fruit::TriangleMesh& m : hollow_hole_meshes_) meshes.push_back(&m);
    renderer_.setExtras(meshes, hollow_key);
    // Each hollow in its state's colour; with one chosen, the others dimmer,
    // and the one under the pointer lit up.
    const bool applied = hs.applied;
    for (std::size_t i = 0; i < n; ++i) {
        const bool lit = sel < 0 || static_cast<int>(i) == sel || static_cast<int>(i) == hollow_hover_;
        const unsigned c = hollowColour(p, i, applied);
        renderer_.setExtraStyle(i, lit ? c : mixRgb(c, 0x6F7682, 0.55), meshes[i] != nullptr, true);
        // The film over a cup's opening, where it seals it.
        const bool open = p.isCup(i) && !(applied && p.ownFixed(i));
        renderer_.setExtraStyle(n + i, 0x5AA9E6, open && meshes[n + i] != nullptr, false,
                                static_cast<int>(i) == sel ? 0.18f : 0.08f);
    }
    // The holes run inside the model: seen through it.
    renderer_.setExtraStyle(2 * n, 0x3D8FE0, true, false, 0.95f, true);      // holes that reach a hollow
    renderer_.setExtraStyle(2 * n + 1, 0xFF6B6B, true, false, 0.95f, true);  // holes that reach none
    renderer_.setExtraStyle(2 * n + 2, 0x3D8FE0, true, false, 0.6f, true);   // the vent suggested, not added
    hollow_hover_ = -1;  // set again by the row under the pointer, next frame
}

void App::syncPlateMarks() {
    const std::optional<fruit::HingeSide> hinge = printer_setup_.hinge;
    const int key = hinge ? 1 + static_cast<int>(*hinge) : 0;
    if (key == plate_marks_key_) return;
    // The words in the view's own semibold, which holds up better than the regular lying far off on the plate.
    renderer_.setPlateMarks(plateMarks(printer_, hinge, {kFontInter_semibold, kFontInter_semibold_size}), key);
    plate_marks_key_ = key;
}

void App::syncScene() {
    syncPlateMarks();
    renderer_.setOverhangTint(0);
    // Every part. With several, the ones not selected are a shade darker.
    // The Model step shows where the repair patched each mesh; where it is
    // placed, a part is red while it doesn't fit there.
    const bool placing_place = screen_ == Screen::Job &&
                               (step_ == Step::Model || (step_ == Step::Orient && orient_view_ == OrientView::Settings));
    // The Risk view's heatmap: what is warmer than fine painted over the model in its own colours.
    const bool heat = doc_ && screen_ == Screen::Job && step_ == Step::Supports && supports_view_ == SupportsView::Risk &&
                      !tip_editing_ && doc_->supports.result &&
                      doc_->supports.fresh(doc_->revision(), doc_->supportSettings()) && risk();
    std::vector<Renderer::ModelDraw> models;
    if (doc_)
        for (const Part& p : doc_->parts()) {
            Renderer::ModelDraw m;
            m.mesh = &p.mesh();
            m.geometry = p.geometryId();
            m.transform = p.transform();
            m.rgb = doc_->partCount() > 1 && p.id() != doc_->selectedId() ? 0x6F7682u : 0xAEB6C4u;
            const std::size_t faces = p.check().triangles;
            const std::size_t patches = screen_ == Screen::Job && step_ == Step::Model ? p.check().repair.patch_faces : 0;
            m.tint_first = faces - std::min(patches, faces);
            m.tint_count = patches;
            m.tint_rgb = 0xF2B84B;
            if (placing_place && !p.fit().fits) {
                m.tint_first = 0;
                m.tint_count = faces;
                m.tint_rgb = 0xD86A6A;
            }
            models.push_back(m);
        }
    renderer_.setModels(models);
    syncCut();
    if (doc_ && screen_ == Screen::Job && step_ == Step::Orient && orient_view_ == OrientView::Hollow) {
        syncHollowScene();
        return;
    }
    if (!doc_ || screen_ != Screen::Job || step_ != Step::Supports) {
        renderer_.clearExtras();
        return;
    }
    const SupportState& s = doc_->supports;
    if (!s.result) {
        renderer_.clearExtras();
        renderer_.setOverhangTint(supportConfig(doc_->placement(), s.setup().forPart(doc_->selectedId())).critical_angle_deg);
        return;
    }
    // What may not print, for these supports (null: not replayed yet, or they are out of date).
    const RiskReport* replay = risk();
    const bool zones_stale = scene_for_ != s.result || zone_mesh_edits_ != s.edits;
    if (scene_for_ != s.result || scene_shown_ != shown_gen_ || scene_risk_.get() != replay || zones_stale) {
        if (zones_stale) {
            // The no-tip zones, yours and what drain holes keep clear, as they lie on the model.
            zone_mesh_ = fruit::TriangleMesh{};
            kept_mesh_ = fruit::TriangleMesh{};
            const fruit::TriangleMesh& model = doc_->placed();
            const fruit::AabbTree& tree = pickTree();
            for (const JobZone& z : zonesFor(*doc_, s.edits, s.result->hollow, -1)) {
                const bool ball = z.from == JobZone::From::Zone && s.edits[static_cast<std::size_t>(z.edit)].through;
                addZonePatch(z.from == JobZone::From::Hole ? kept_mesh_ : zone_mesh_, z.z, ball, model, tree);
            }
            zone_mesh_edits_ = s.edits;
        }
        if (scene_for_ != s.result || scene_shown_ != shown_gen_) {
            tip_meshes_.assign(5, fruit::TriangleMesh{});
            for (const auto& p : shownTips())
                addMarker(tip_meshes_[static_cast<std::size_t>(p.category)], p.pos, 0.3 + 0.5 * p.tip_diameter);
            detail_mesh_ = s.result->details ? s.result->details->mesh() : fruit::TriangleMesh{};
        }
        // The tips that may let go, by how likely: a little bigger than a tip's own mark, so they show over it.
        risk_tip_meshes_.assign(3, fruit::TriangleMesh{});
        if (replay)
            for (const RiskTip& t : replay->tips)
                addMarker(risk_tip_meshes_[static_cast<std::size_t>(t.band) - 1], t.at, 0.45 + 0.5 * t.diameter);
        scene_for_ = s.result;
        scene_shown_ = shown_gen_;
        scene_risk_ = replay ? risk_report_ : nullptr;
        ++scene_key_;
    }
    // The tree; the tips by kind; then the Risk view's: the tips that may let go, by band.
    std::vector<const fruit::TriangleMesh*> meshes{&s.result->mesh};
    for (const auto& t : tip_meshes_) meshes.push_back(&t);
    for (const auto& t : risk_tip_meshes_) meshes.push_back(&t);
    // The heatmap's steps, by what it is coloured by (step 0 is the model's own colour).
    for (int of = 0; of < 2; ++of)
        for (int st = 0; st < kHeatSteps; ++st)
            meshes.push_back(replay && st > 0 ? &replay->heat[of].steps[st] : nullptr);
    // The slots and holes kept clear, filled in (the Why view).
    meshes.push_back(&detail_mesh_);
    meshes.push_back(&zone_mesh_);
    meshes.push_back(&kept_mesh_);
    renderer_.setExtras(meshes, scene_key_);
    const bool fresh = s.fresh(doc_->revision(), doc_->supportSettings());
    const bool why = supports_view_ == SupportsView::Why;
    const bool risky = supports_view_ == SupportsView::Risk && !tip_editing_;
    // While editing, only the tips: the tree and raft would hide them. In the Why view dimmed, so the tips'
    // colours show; in the Risk view darker still, under the model's own grey, so the model and its paint do.
    renderer_.setExtraStyle(0, fresh ? (risky ? 0x474D58u : why ? 0x6B7380u : 0xE2E6EDu) : 0x3A404Bu,
                            supports_view_ != SupportsView::TipsOnly && !tip_editing_);
    // Island, overhang, extra hold, steadying, by hand (yours: the accent while editing). In the Risk view
    // they are all dimmed: the colour is for the ones that may let go.
    static const unsigned kWhy[5] = {0xFF8F3F, 0x5B9BD5, 0xB48EF0, 0x5BD69A, 0xF2F4F7};
    for (std::size_t i = 0; i < 5; ++i) renderer_.setExtraStyle(i + 1, why ? kWhy[i] : risky ? 0x8A92A0u : 0xF2F4F7u, fresh);
    if (tip_editing_) renderer_.setExtraStyle(5, 0xFF8F3F, true);
    static const RiskBand kBands[3] = {RiskBand::May, RiskBand::Likely, RiskBand::VeryLikely};
    for (std::size_t b = 0; b < 3; ++b) renderer_.setExtraStyle(6 + b, riskColour(kBands[b]), risky && fresh && replay);
    for (int of = 0; of < 2; ++of)
        for (int st = 0; st < kHeatSteps; ++st)
            renderer_.setExtraStyle(9 + static_cast<std::size_t>(of * kHeatSteps + st), heatStepColour(st),
                                    heat && st > 0 && static_cast<int>(risk_heat_of_) == of, true);
    renderer_.setExtraStyle(9 + 2 * static_cast<std::size_t>(kHeatSteps), kKeptClearColour, why && fresh && !tip_editing_);
    // The no-tip zones, on every view but Risk (its colours are for what may let go): yours, then the app's.
    const bool zones_on = (show_zones_ || tip_editing_) && fresh && supports_view_ != SupportsView::Risk;
    renderer_.setExtraStyle(10 + 2 * static_cast<std::size_t>(kHeatSteps), kKeptClearColour, zones_on, true, 0.55f);
    renderer_.setExtraStyle(11 + 2 * static_cast<std::size_t>(kHeatSteps), 0x8FE0E6, zones_on, true, 0.35f);
}

void App::chooseSample() {
    platform::openFileDialog(window_, {{"Print files from SatelLite", "goo"}}, [this](const std::string& path) {
        if (!path.empty()) useSample(path);
    });
}

void App::useSample(const std::string& path) {
    if (!doc_) return;
    try {
        doc_->print.settings.sample = loadSample(path);
        doc_->print.settings.sample_path = path;
        log::info("print settings from " + path);
    } catch (const std::exception& e) {
        showError("Couldn't read that print file", e.what());
    }
}

void App::setExposures(double normal_s, double bottom_s) {
    if (!doc_) return;
    doc_->print.settings.exposure = std::max(0.0, normal_s);
    doc_->print.settings.bottom_exposure = std::max(0.0, bottom_s);
}

std::shared_ptr<const PrintPlan> App::printPlan() {
    if (!doc_ || !doc_->layers.result) return nullptr;
    const auto& lr = doc_->layers.result;
    const double raft = !doc_->supports.result ? 0.0 : doc_->supports.result->thinnestRaft();
    PrintSettings s = doc_->print.settings;
    s.flip_x = printer_setup_.orientation_confirmed && printer_setup_.flip_x;
    s.flip_y = printer_setup_.orientation_confirmed && printer_setup_.flip_y;
    const bool same = plan_ && plan_layers_ == lr && plan_raft_ == raft && plan_settings_.sample == s.sample &&
                      static_cast<const PrintEdits&>(plan_settings_) == static_cast<const PrintEdits&>(s) &&
                      plan_settings_.flip_x == s.flip_x && plan_settings_.flip_y == s.flip_y;
    if (!same) {
        plan_ = std::make_shared<const PrintPlan>(planPrint(*doc_, *lr, raft, s));
        plan_layers_ = lr;
        plan_settings_ = s;
        plan_raft_ = raft;
    }
    return plan_;
}

std::string App::printBlocker() {
    switch (needFor(Step::Print)) {
        case Need::Nothing: break;
        case Need::Fit: return "Make it fit the plate first.";
        case Need::Supports: return "Generate supports first; the Layers place then cuts the layers.";
        case Need::FreshSupports: return "The supports are out of date: generate them again first.";
        case Need::Layers: return "Open Layers first: it cuts the layers.";
    }
    if (!doc_->supports.result->validation.floating.empty())
        return "Parts start in mid-air: add tips with the Supports tool.";
    const auto plan = printPlan();
    if (!plan->fits) return "The model and supports reach past the printer's build volume.";
    if (!plan->ready) return plan->why_not;
    // (The replay of the print gives way to saving: it never holds a print up.)
    if (jobs_.busy() && !checkingRisk()) return "Wait for the current task to finish.";
    return "";
}

void App::savePrint() {
    if (!printBlocker().empty()) return;
    // Asked once per launch until the orientation check has confirmed it.
    if (!orientation_asked_ && !printer_setup_.orientation_confirmed) {
        orientation_ask_ = true;
        return;
    }
    const std::string name = doc_->name + ".goo";
#if FRUIT_WIFI
    if (send_wifi_) {
        // Written and checked here first, then sent from the dialog.
        const auto dir = std::filesystem::temp_directory_path() / "FruitSlicer outgoing";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        savePrintTo((dir / name).string(), "", true);
        return;
    }
#endif
    if (drive_choice_ >= 0 && drive_choice_ < static_cast<int>(drives_.size())) {
        const platform::Volume& v = drives_[static_cast<std::size_t>(drive_choice_)];
        const std::string path = (std::filesystem::path(v.path) / name).string();
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec)) {
            // One of that name is on the drive already: Replace or Cancel.
            replace_ = ReplaceDialog{true, path, v.name};
            return;
        }
        savePrintTo(path, v.name);
        return;
    }
    const char* docs = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    std::error_code ec;
    const std::filesystem::path folder = !prefs_.goo_folder.empty() && std::filesystem::is_directory(prefs_.goo_folder, ec)
                                             ? std::filesystem::path(prefs_.goo_folder)
                                             : std::filesystem::path(docs ? docs : ".");
    platform::saveFileDialog(window_, {{"Print files", "goo"}}, (folder / name).string(), [this](const std::string& path) {
        if (path.empty()) return;
        Preferences p = prefs_;  // the next save starts here
        p.goo_folder = std::filesystem::path(path).parent_path().string();
        setPreferences(p);
        savePrintTo(path, driveHolding(path, platform::removableVolumes()));  // a folder on a USB drive is the drive
    });
}

void App::savePrintAfterAsking() {
    orientation_asked_ = true;
    orientation_ask_ = false;  // answered (the next question may be about replacing a file)
    savePrint();
}

void App::answerReplace(bool replace) {
    const ReplaceDialog asked = replace_;
    replace_ = ReplaceDialog{};
    // The new file is written and checked before the old one goes.
    if (replace && !asked.path.empty()) savePrintTo(asked.path, asked.drive);
}

void App::savePrintTo(const std::string& path, const std::string& drive, bool to_send) {
    if (const std::string why = printBlocker(); !why.empty()) {
        showError("Couldn't save the print file", why);
        return;
    }
    const auto plan = printPlan();
    orientation_asked_ = true;
    orientation_ask_ = false;
    auto snap = std::make_shared<const Document>(*doc_);
    auto layers = doc_->layers.result;
    auto supports = doc_->supports.result;
    auto out = std::make_shared<SaveResult>();
    std::weak_ptr<Document> target = doc_;
    const std::string name = std::filesystem::path(path).filename().string();
    jobs_.start(
        "Saving " + name,
        [snap, layers, supports, plan, path, drive, out](const fruit::JobControl& ctl) {
            *out = gui::savePrint(*snap, *layers, supports->mesh, *plan, path, !drive.empty(), ctl);
        },
        [this, target, layers, drive, out, name, to_send](std::exception_ptr err) {
            const auto d = target.lock();
            if (!d) return;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't save " + name, e.what());
                }
                return;
            }
#if FRUIT_WIFI
            if (to_send) {
                send_ = SendDialog{};
                send_.open = true;
                send_.file = std::make_shared<const SaveResult>(std::move(*out));
                if (!send_.file->good) {
                    send_.problem = "The file did not read back as it was written, so it was not sent. Save it again.";
                    return;
                }
                findPrinters();
                return;
            }
#else
            (void)to_send;  // only ever true with Wi-Fi sending built in
#endif
            d->print.saved = std::make_shared<const SaveResult>(std::move(*out));
            d->print.saved_from = layers;
            d->print.drive = drive;
            log::info("saved " + d->print.saved->path + ": " + std::to_string(d->print.saved->written.layers) +
                      " layers, read back " + (d->print.saved->check.checksums_ok ? "ok" : "FAILED"));
        });
}

#if FRUIT_WIFI
void App::findPrinters() {
    if (!printer_hosts_loaded_ && !opts_.deterministic) {
        printer_hosts_ = loadPrinterAddresses((std::filesystem::path(platform::dataDir()) / "printers.json").string());
        printer_hosts_loaded_ = true;
    }
    send_.problem.clear();
    auto found = std::make_shared<std::vector<fruit::net::PrinterInfo>>();
    const auto hosts = printer_hosts_;
    const NetPorts ports = net_ports_;
    jobs_.start(
        "Looking for printers",
        [found, hosts, ports](const fruit::JobControl& ctl) { *found = gui::findPrinters(hosts, ports, ctl); },
        [this, found](std::exception_ptr err) {
            send_.searched = true;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    send_.problem = std::string("Couldn't search the network: ") + e.what();
                }
                return;
            }
            // Keep the one chosen, if it answered again.
            const std::string was = send_.chosen >= 0 && send_.chosen < static_cast<int>(send_.printers.size())
                                        ? send_.printers[static_cast<std::size_t>(send_.chosen)].mainboardId
                                        : std::string();
            send_.printers = *found;
            send_.chosen = -1;
            for (std::size_t i = 0; i < send_.printers.size(); ++i)
                if (send_.printers[i].mainboardId == was) send_.chosen = static_cast<int>(i);
            if (send_.chosen < 0 && send_.printers.size() == 1) send_.chosen = 0;
            log::info("printers found: " + std::to_string(send_.printers.size()));
        });
}

void App::addPrinter(const std::string& host_in) {
    std::string host = host_in;
    host.erase(0, host.find_first_not_of(" \t"));
    host.erase(host.find_last_not_of(" \t") + 1);
    if (host.empty()) return;
    send_.problem.clear();
    auto info = std::make_shared<fruit::net::PrinterInfo>();
    const NetPorts ports = net_ports_;
    jobs_.start(
        "Asking " + host, [info, host, ports](const fruit::JobControl&) { *info = probePrinter(host, ports); },
        [this, info, host](std::exception_ptr err) {
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    send_.problem = e.what();
                }
                return;
            }
            int at = -1;
            for (std::size_t i = 0; i < send_.printers.size(); ++i)
                if (send_.printers[i].mainboardId == info->mainboardId) at = static_cast<int>(i);
            if (at < 0) {
                send_.printers.push_back(*info);
                at = static_cast<int>(send_.printers.size()) - 1;
            }
            send_.chosen = at;
            send_.address[0] = 0;
            if (std::find(printer_hosts_.begin(), printer_hosts_.end(), host) == printer_hosts_.end()) {
                printer_hosts_.push_back(host);
                if (!opts_.deterministic) {
                    try {
                        savePrinterAddresses((std::filesystem::path(platform::dataDir()) / "printers.json").string(),
                                             printer_hosts_);
                    } catch (const std::exception& e) {
                        log::error(std::string("printer addresses not saved: ") + e.what());
                    }
                }
            }
        });
}

void App::sendToPrinter() {
    if (!send_.file || !send_.file->good || send_.chosen < 0 ||
        send_.chosen >= static_cast<int>(send_.printers.size()))
        return;
    send_.problem.clear();
    send_.sent.reset();
    const fruit::net::PrinterInfo printer = send_.printers[static_cast<std::size_t>(send_.chosen)];
    const std::string path = send_.file->path;
    const bool start = send_.start_print;
    const NetPorts ports = net_ports_;
    auto out = std::make_shared<SendResult>();
    send_.send_started = static_cast<double>(SDL_GetTicks()) / 1000.0;
    jobs_.start(
        "Sending " + std::filesystem::path(path).filename().string(),
        [printer, path, start, ports, out](const fruit::JobControl& ctl) {
            *out = gui::sendToPrinter(printer, path, start, ports, ctl);
        },
        [this, out](std::exception_ptr err) {
            send_.send_started = -1;
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                    send_.problem = "Sending was cancelled. Nothing was left on the printer.";
                } catch (const std::exception& e) {
                    send_.problem = std::string("Couldn't send it: ") + e.what();
                }
                return;
            }
            send_.sent = std::make_shared<const SendResult>(std::move(*out));
            log::info("sent " + send_.sent->upload.remoteName + " to " + send_.sent->printer +
                      (send_.sent->started ? ", printing" : ""));
        });
}

void App::closeSend() {
    if (jobs_.busy()) jobs_.cancel();
    send_.open = false;
}

void App::useMockPrinter(bool silent) {
    printer_hosts_ = {"127.0.0.1"};
    printer_hosts_loaded_ = true;
    net_ports_.broadcast = false;  // scripts never ask the real network
    if (silent) {
        mock_printer_.reset();
        net_ports_.udp = net_ports_.control = 9;  // the discard port: nothing answers
        return;
    }
    auto mock = std::make_shared<fruit::net::testing::MockPrinter>();
    net_ports_.udp = mock->udpPort();
    net_ports_.control = mock->controlPort();
    mock_printer_ = mock;
}
#endif

void App::setPrinterSetup(const PrinterSetup& s) {
    printer_setup_ = s;
    if (!opts_.deterministic) {
        try {
            savePrinterSetup(settingsFile(), s);
        } catch (const std::exception& e) {
            showError("Couldn't save your printer settings", e.what());
        }
    }
    applyPrinterSetup();
}

void App::applyPrinterSetup() {
    if (!doc_) return;
    // Extra hold away from the hinge only once the orientation is confirmed:
    // a mirrored image would put it on the wrong side.
    SupportChoices c = doc_->supports.choices;
    c.hinge = printer_setup_.orientation_confirmed ? printer_setup_.hinge : std::nullopt;
    if (!(c == doc_->supports.choices)) setJobChoices(c);
}

// ---- Settings, About and first-run setup ----

std::string App::dataFolder() const {
    // Scripted runs never touch this computer's own folder.
    return opts_.deterministic ? (std::filesystem::temp_directory_path() / "fruitslicer-script-data").string()
                               : platform::dataDir();
}

void App::setPreferences(const Preferences& p) {
    if (p == prefs_) return;
    prefs_ = p;
    fruit::setDefaultThreads(p.cores);
    if (!opts_.deterministic) {
        try {
            savePreferences(preferencesFile(), p);
        } catch (const std::exception& e) {
            showError("Couldn't save your settings", e.what());
        }
    }
}

int App::viewSamples() const { return opts_.deterministic || !prefs_.smooth_view ? 0 : opts_.msaa_samples; }

void App::revealLog() { platform::revealFile(log::path()); }

void App::openSourcePage() {
    if (!opts_.deterministic) SDL_OpenURL("https://github.com/anyosag/FruitSlicer");
}

void App::startSetup() {
    setup_step_ = 0;
    // The print settings step shows what new jobs start with now.
    const Resin& r = newJobResin();
    const PrintEdits& e = r.print;
    setup_typed_ = r.sample_path.empty() && e.exposure > 0;
    typed_defaults_ = {e.exposure, e.bottom_exposure, e.bottom_layers >= 0 ? e.bottom_layers : printer_.bottom_layers,
                       e.transition_layers >= 0 ? e.transition_layers : printer_.transition_layers};
    screen_ = Screen::Setup;
}

void App::finishSetup(Screen then) {
    PrinterSetup s = printer_setup_;
    s.setup_done = true;
    setPrinterSetup(s);
    screen_ = then;
}

void App::chooseDefaultSample() {
    platform::openFileDialog(window_, {{"Print files from SatelLite", "goo"}}, [this](const std::string& path) {
        if (!path.empty()) useDefaultSample(path);
    });
}

void App::useDefaultSample(const std::string& goo) {
    replaceResinSampleFile(newJobResin().id, goo);
    if (!newJobResin().sample_path.empty()) setup_typed_ = false;
}

void App::useTypedDefaults() {
    Resin r = newJobResin();
    r.sample_path.clear();
    r.sample_name.clear();
    r.print.exposure = std::max(0.0, typed_defaults_.exposure);
    r.print.bottom_exposure = std::max(0.0, typed_defaults_.bottom_exposure);
    r.print.bottom_layers = typed_defaults_.bottom_layers;
    r.print.transition_layers = typed_defaults_.transition_layers;
    storeResin(r);
}

// ---- Resins ----

std::string App::resinsDir() const { return (std::filesystem::path(dataFolder()) / "resins").string(); }

const Resin* App::resinById(const std::string& id) const {
    for (const Resin& r : resins_)
        if (r.id == id) return &r;
    return nullptr;
}

const Resin& App::newJobResin() const {
    const Resin* r = resinById(printer_setup_.resin);
    return r ? *r : resins_.front();
}

void App::storeResin(const Resin& r) {
    bool found = false;
    for (Resin& x : resins_)
        if (x.id == r.id) {
            x = r;
            found = true;
        }
    if (!found) resins_.push_back(r);
    std::sort(resins_.begin(), resins_.end(), resinOrder);
    if (!opts_.deterministic) {
        try {
            saveResin(resinsDir(), r);
        } catch (const std::exception& e) {
            showError("Couldn't save the resin", e.what());
        }
    }
}

void App::applyResin(Document& d, const Resin& r) {
    d.print.settings = printSettingsFor(r);
    SupportChoices c = d.supports.choices;
    c.resin = r.name;
    c.profile = r.profile;
    c.usual_tip = usualTipFor(r.profile);  // the usual tip the resin measured
    d.supports.choices = c;
}

void App::setNewJobResin(const std::string& id) {
    if (!resinById(id)) return;
    PrinterSetup s = printer_setup_;
    s.resin = id;
    setPrinterSetup(s);
}

void App::useResinForJob(const std::string& id) {
    resin_menu_ = false;
    const Resin* r = resinById(id);
    if (!doc_ || !r) return;
    applyResin(*doc_, *r);
    // How it stands is scored with the resin's values: score again.
    for (const Part& part : doc_->parts()) {
        doc_->orientOf(part.id()).now_revision = -1;
        doc_->orientOf(part.id()).results_revision = -1;
    }
    log::info("resin for this job: " + r->name);
}

std::string App::keepHeader(const std::string& goo) {
    return keepSampleHeader(goo, (std::filesystem::path(dataFolder()) / "print settings").string());
}

void App::newResinFromGoo() {
    platform::openFileDialog(window_, {{"Print files from SatelLite", "goo"}}, [this](const std::string& path) {
        if (!path.empty()) newResinFromGooFile(path);
    });
}

void App::newResinFromGooFile(const std::string& goo) {
    try {
        Resin r;
        r.sample_path = keepHeader(goo);
        r.sample_name = std::filesystem::path(goo).filename().string();
        r.name = freeResinName(resins_, std::filesystem::path(goo).stem().string());
        r.id = newResinId(resins_, r.name);
        storeResin(r);
        resin_selected_ = r.id;
    } catch (const std::exception& e) {
        showError("Couldn't use that print file", e.what());
    }
}

void App::importResin() {
    platform::openFileDialog(window_, {{"Resin profiles", "json"}}, [this](const std::string& path) {
        if (!path.empty()) importResinFile(path);
    });
}

void App::importResinFile(const std::string& path) {
    try {
        const Resin r = resinFromProfileFile(path, resins_);
        storeResin(r);
        resin_selected_ = r.id;
    } catch (const std::exception& e) {
        showError("Couldn't import that profile", e.what());
    }
}

void App::duplicateResin(const std::string& id) {
    const Resin* from = resinById(id);
    if (!from) return;
    Resin r = *from;
    r.name = freeResinName(resins_, from->name);
    r.id = newResinId(resins_, r.name);
    r.plates.clear();  // the plates printed were for the other one
    storeResin(r);
    resin_selected_ = r.id;
}

void App::renameResin(const std::string& id, const std::string& name) {
    const Resin* from = resinById(id);
    if (!from || name.empty() || name == from->name) return;
    Resin r = *from;
    r.name = freeResinName(resins_, name);
    storeResin(r);
}

void App::setResinPrintValue(const std::string& id, const std::string& key, double value) {
    const Resin* from = resinById(id);
    if (!from) return;
    Resin r = *from;
    const auto sample = resinSample(r);
    setPrintValue(r, sample.get(), printer_, key, value);
    if (!(r == *from)) storeResin(r);
}

void App::resetResinPrintRow(const std::string& id, const std::string& row) {
    const Resin* from = resinById(id);
    if (!from) return;
    Resin r = *from;
    resetPrintRow(r.print, row);
    if (!(r == *from)) storeResin(r);
}

void App::setResinSupportValue(const std::string& id, const std::string& key, double value) {
    const Resin* from = resinById(id);
    if (!from) return;
    Resin r = *from;
    r.profile = withResinValue(r.profile, key, value);
    if (!(r == *from)) storeResin(r);
}

void App::resetResinSupportRow(const std::string& id, const std::string& label) {
    const Resin* from = resinById(id);
    const AdvancedSetting* s = advancedRow(label);
    if (!from || !s) return;
    Resin r = *from;
    r.profile = withoutResinRow(r.profile, *s);
    if (!(r == *from)) storeResin(r);
}

void App::deleteResin(const std::string& which) {
    const std::string id = which;  // `which` may be resin_to_delete_ or a resin's own id
    resin_to_delete_.clear();
    if (resins_.size() <= 1 || !resinById(id)) return;  // one always stays
    std::erase_if(resins_, [&](const Resin& r) { return r.id == id; });
    if (!opts_.deterministic) removeResin(resinsDir(), id);
    std::error_code ec;
    std::filesystem::remove_all(platesDir(id), ec);  // its plates' manifests and scores
    if (printer_setup_.resin == id) setNewJobResin(resins_.front().id);
    if (resin_selected_ == id) resin_selected_ = newJobResin().id;
}

void App::replaceResinSample(const std::string& id) {
    platform::openFileDialog(window_, {{"Print files from SatelLite", "goo"}}, [this, id](const std::string& path) {
        if (!path.empty()) replaceResinSampleFile(id, path);
    });
}

void App::replaceResinSampleFile(const std::string& id, const std::string& goo) {
    const Resin* from = resinById(id);
    if (!from) return;
    try {
        Resin r = *from;
        r.sample_path = keepHeader(goo);
        r.sample_name = std::filesystem::path(goo).filename().string();
        // Edits were made against the old file; the density and the height
        // correction are the resin's own.
        PrintEdits kept;
        kept.density = r.print.density;
        kept.height_correction = r.print.height_correction;
        r.print = kept;
        resin_samples_.erase(r.sample_path);  // the same name may hold another file now
        storeResin(r);
        log::info("print settings for " + r.name + " from " + goo);
    } catch (const std::exception& e) {
        showError("Couldn't use that print file", e.what());
    }
}

// ---- Resin test plates ----

std::string App::platesDir(const std::string& resin_id) const {
    return (std::filesystem::path(dataFolder()) / "plates" / resin_id).string();
}

PlateFiles App::keptPlate(const Resin& r, const std::string& kind) const {
    PlateFiles f;
    if (const auto it = r.plates.find(kind); it != r.plates.end()) f = it->second;
    const std::string base = (std::filesystem::path(platesDir(r.id)) / kind).string();
    f.manifest = base + ".json";
    f.results = base + ".results.csv";
    return f;
}

void App::notePlate(const std::string& resin_id, const std::string& kind, const PlateFiles& f) {
    const Resin* found = resinById(resin_id);
    if (!found) return;  // deleted meanwhile
    Resin r = *found;
    PlateFiles noted = f;
    noted.manifest.clear();  // these follow from the resin's id
    noted.results.clear();
    r.plates[kind] = noted;
    storeResin(r);
}

bool App::onRemovableDrive(const std::string& path) const {
    for (const platform::Volume& v : platform::removableVolumes())
        if (onVolume(path, v)) return true;
    return false;
}

void App::openPlate(const std::string& kind) {
    if (!isPlateKind(kind)) return;
    plate_kind_ = kind;
    plate_selected_ = 1;
    screen_ = Screen::Plate;
}

const fruit::CalibrationPlate& App::plate() {
    plate_jobs_.wait();  // one being made already: it lands in plates_
    auto& p = plates_[plate_kind_];
    if (!p) p = std::make_shared<const fruit::CalibrationPlate>(makePlate(plate_kind_, printer_, printer_setup_.hinge));
    return *p;
}

const fruit::CalibrationPlate* App::plateIfMade() {
    const auto it = plates_.find(plate_kind_);
    if (it != plates_.end() && it->second) return it->second.get();
    if (plate_jobs_.busy()) return nullptr;
    const std::string kind = plate_kind_;
    const fruit::PrinterProfile printer = printer_;
    const std::optional<fruit::HingeSide> hinge = printer_setup_.hinge;
    auto made = std::make_shared<std::shared_ptr<const fruit::CalibrationPlate>>();
    plate_jobs_.start(
        "Making the " + plateWord(kind) + " plate",
        [kind, printer, hinge, made](const fruit::JobControl&) {
            *made = std::make_shared<const fruit::CalibrationPlate>(makePlate(kind, printer, hinge));
        },
        [this, kind, made](std::exception_ptr err) {
            if (!err && *made) {
                auto& slot = plates_[kind];
                if (!slot) slot = *made;
                return;
            }
            try {
                if (err) std::rethrow_exception(err);
            } catch (const fruit::Cancelled&) {
            } catch (const std::exception& e) {
                showError("Couldn't make the " + plateWord(kind) + " plate", e.what());
            }
        });
    return nullptr;
}

void App::savePlate(bool goo) {
    const char* docs = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    std::error_code ec;
    // A print file starts where the last one went.
    const std::filesystem::path folder = goo && !prefs_.goo_folder.empty() &&
                                                 std::filesystem::is_directory(prefs_.goo_folder, ec)
                                             ? std::filesystem::path(prefs_.goo_folder)
                                             : std::filesystem::path(docs ? docs : ".");
    const std::string name = plate_kind_ + (goo ? ".goo" : ".stl");
    platform::saveFileDialog(window_, {{goo ? "Print files" : "STL", goo ? "goo" : "stl"}}, (folder / name).string(),
                             [this, goo](const std::string& path) {
                                 if (path.empty()) return;
                                 if (goo) {
                                     Preferences p = prefs_;
                                     p.goo_folder = std::filesystem::path(path).parent_path().string();
                                     setPreferences(p);
                                 }
                                 savePlateTo(path);
                             });
}

void App::savePlateTo(const std::string& path) {
    const std::string kind = plate_kind_;
    plate();  // made once per kind
    const std::shared_ptr<const fruit::CalibrationPlate> made = plates_[kind];
    const Resin& resin = newJobResin();
    const std::string resin_id = resin.id;
    PlateFiles files = keptPlate(resin, kind);
    files.file = path;
    // Once the plate file is written: its manifest, and a blank score sheet
    // (or this same plate's scores so far), kept with the resin.
    auto keep = [this, made, files, resin_id, kind]() mutable {
        try {
            keepPlate(*made, files);
            notePlate(resin_id, kind, files);
            log::info("saved the " + kind + " plate to " + files.file);
        } catch (const std::exception& e) {
            showError("Couldn't keep the plate's score sheet", e.what());
        }
    };
    if (std::filesystem::path(path).extension() != ".goo") {
        try {
            fruit::writeStl(path, made->mesh);
        } catch (const std::exception& e) {
            showError("Couldn't save the plate", e.what());
            return;
        }
        keep();
        return;
    }
    // A print file with the resin's own print settings, and the image
    // orientation fix once the check has confirmed it.
    PrintSettings ps = printSettingsFor(resin);
    ps.flip_x = printer_setup_.orientation_confirmed && printer_setup_.flip_x;
    ps.flip_y = printer_setup_.orientation_confirmed && printer_setup_.flip_y;
    const fruit::GooPrintRequest req =
        printRequest(ps, ps.sample ? fruit::gooLayerHeight(*ps.sample) : printer_.layer_height);
    std::shared_ptr<const fruit::GooPrintSetup> setup;
    try {
        setup = std::make_shared<const fruit::GooPrintSetup>(fruit::buildGooSetup(printer_, req));
    } catch (const std::exception& e) {
        showError("The resin has no print settings yet",
                  "Add them on the Resins page, or save the STL and slice it in SatelLite. (" + std::string(e.what()) +
                      ")");
        return;
    }
    // Tips cured with the bottom or transition exposure would hold more than
    // they do in a model, and the fit would trust them too much.
    {
        const auto& h = setup->header.print;
        const double first = fruit::minRaftThickness(h.bottom_layers, h.transition_layers,
                                                     fruit::gooLayerHeight(setup->header));
        const double tips_from = made->settings.value("elevation", 0.0) - made->settings.value("head_length", 0.0);
        if (first > tips_from - 1e-9) {
            showError("The resin's first layers reach the plate's tips",
                      "Its bottom and transition layers come to " + strf("%.2f mm", first) + ", and the tips start at " +
                          strf("%.1f mm", tips_from) +
                          ", so they'd be cured longer than in a model. Use fewer bottom or transition layers.");
            return;
        }
    }
    const bool removable = onRemovableDrive(path);
    auto out = std::make_shared<SaveResult>();
    std::string what = plateTitle(kind);
    what[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(what[0])));
    jobs_.start(
        "Saving the " + what,
        [made, setup, path, removable, out](const fruit::JobControl& ctl) {
            *out = saveMeshPrint(made->mesh, *setup, path, removable, ctl);
        },
        [this, out, keep](std::exception_ptr err) mutable {
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't save the plate", e.what());
                }
                return;
            }
            if (!out->good) {
                std::error_code ec;
                std::filesystem::remove(out->path, ec);
                showError("The plate's print file didn't read back as it was written",
                          "It was removed, so it can't be printed by mistake. Save it again, or try another drive.");
                return;
            }
            keep();
        });
}

void App::openScores(const std::string& kind) {
    if (!isPlateKind(kind)) return;
    plate_kind_ = kind;
    scores_.reset();
    ++scores_revision_;
    screen_ = Screen::Score;
    const Resin& resin = newJobResin();
    if (!resin.plates.count(kind)) return;  // the page offers to save the plate first
    scores_resin_ = resin.id;
    try {
        scores_ = std::make_shared<PlateScores>(loadScores(keptPlate(resin, kind)));
        score_selected_ = nextToScore(*scores_, 0);  // the first not scored yet
    } catch (const std::exception& e) {
        showError("Couldn't read the scores", e.what());
    }
}

void App::setScore(int id, Outcome o, int scar, const std::string& notes, int tips_let_go) {
    const Resin* resin = scores_ ? resinById(scores_resin_) : nullptr;
    if (!resin) return;
    PlateScores next = *scores_;
    bool found = false;
    for (auto& c : next.coupons) {
        if (c.id != id) continue;
        found = true;
        c.recorded = o != Outcome::None;
        c.ok = o == Outcome::Held;
        c.partial = o == Outcome::Partly;
        c.scar = o == Outcome::Held || o == Outcome::Partly ? std::clamp(scar, 0, 5) : 0;  // nothing left to mark
        c.tips_let_go = o == Outcome::Partly && tips_let_go > 0 ? tips_let_go : -1;
        c.notes = notes;
    }
    if (!found) return;
    PlateFiles f = keptPlate(*resin, plate_kind_);
    try {
        saveScores(f, next);
    } catch (const std::exception& e) {
        showError("Couldn't save the score", e.what());
        return;
    }
    *scores_ = std::move(next);
    ++scores_revision_;
    notePlate(scores_resin_, plate_kind_, f);
}

void App::importScores() {
    platform::openFileDialog(window_, {{"Score sheets", "csv"}}, [this](const std::string& path) {
        if (!path.empty()) importScoresFile(path);
    });
}

void App::importScoresFile(const std::string& csv) {
    try {
        const PlateScores s = readScoreSheet(csv);
        const Resin& resin = newJobResin();
        const std::string resin_id = resin.id;
        PlateFiles f = keptPlate(resin, s.kind);
        // The plate the sheet came with ("tips.stl.results.csv": "tips.stl").
        f.file = csv.substr(0, csv.size() - std::string(".results.csv").size());
        keepScores(s, f);
        notePlate(resin_id, s.kind, f);
        openScores(s.kind);
        log::info("imported " + std::to_string(s.scored()) + " scores for the " + s.kind + " plate from " + csv);
    } catch (const std::exception& e) {
        showError("Couldn't read that score sheet", e.what());
    }
}

// ---- Fit ----

void App::openFit() {
    screen_ = Screen::Fit;
    fit_.reset();
    const Resin& r = newJobResin();
    fit_resin_ = r.id;
    std::vector<fruit::PlateResults> plates;
    for (const char* kind : kPlateKinds) {
        if (!r.plates.count(kind)) continue;
        const PlateFiles f = keptPlate(r, kind);
        try {
            plates.push_back(fruit::loadPlateResults(f.manifest, f.results));
        } catch (const std::exception& e) {
            showError("Couldn't read the " + std::string(kind) + " plate's scores", e.what());
        }
    }
    fruit::FitOptions o;
    o.resin = r.name;
    const PrintSettings ps = printSettingsFor(r);
    const fruit::GooHeader h = fruit::printHeader(printer_, printRequest(ps, printer_.layer_height));
    o.layer_height = fruit::gooLayerHeight(h);
    o.exposure_s = h.print.exposure;
    fit_ = std::make_shared<const FitSummary>(summarizeFit(plates, o, r));
}

nlohmann::json App::fittedProfile() const {
    const Resin* r = resinById(fit_resin_);
    if (!fit_ || !r) return nullptr;
    return mergedProfile(r->profile, fit_->profile, fit_->kinds);
}

bool App::fitInUse() const {
    const Resin* r = resinById(fit_resin_);
    return fit_ && r && !fit_->kinds.empty() && r->profile == fittedProfile();
}

void App::useFit() {
    const Resin* found = resinById(fit_resin_);
    if (!fit_ || !found || fit_->kinds.empty()) return;
    Resin r = *found;
    r.profile = fittedProfile();
    storeResin(r);
    log::info("fitted " + r.name + " from its plates: " + profileState(r.profile));
}

void App::saveFitAs() {
    const Resin* r = resinById(fit_resin_);
    if (!fit_ || !r || fit_->kinds.empty()) return;
    const char* docs = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    const std::string start = (std::filesystem::path(docs ? docs : ".") / (r->name + " profile.json")).string();
    platform::saveFileDialog(window_, {{"Resin profiles", "json"}}, start, [this](const std::string& path) {
        if (!path.empty()) saveFitTo(path);
    });
}

void App::saveFitTo(const std::string& path) {
    const nlohmann::json p = fittedProfile();
    if (p.is_null()) return;
    std::ofstream out(path, std::ios::trunc);
    out << p.dump(2) << "\n";
    out.flush();
    if (!out) {
        showError("Couldn't save the profile", "Writing " + std::filesystem::path(path).filename().string() + " failed.");
        return;
    }
    log::info("saved the fitted profile to " + path);
}

// ---- A/B test ----

std::string App::abDir() const { return (std::filesystem::path(dataFolder()) / "ab").string(); }

void App::openABSetup() {
    screen_ = Screen::ABSetup;
    if (!abBlocker().empty()) return;
    const fruit::ABPlateFit& f = abFit();
    if (ab_copies_ < 2 || ab_copies_ > f.capacity) ab_copies_ = defaultABCopies(f.capacity);
}

const fruit::ABPlateFit& App::abFit() {
    const void* key = doc_ && doc_->supports.result ? doc_->supports.result.get() : nullptr;
    if (key != ab_fit_for_) {
        ab_fit_for_ = key;
        ab_fit_ = key ? fruit::abPlateFit(doc_->placed(), doc_->supports.result->mesh, printer_) : fruit::ABPlateFit{};
    }
    return ab_fit_;
}

std::string App::abBlocker() const {
    if (!doc_) return "Open a job first: the test prints copies of its model.";
    if (!doc_->supports.result) return "Generate the job's supports first: the A copies carry them.";
    if (!doc_->supports.fresh(doc_->revision(), doc_->supportSettings()))
        return "The job's supports are out of date: generate them again first.";
    return "";
}

void App::setABCopies(int n) {
    if (!abBlocker().empty()) return;
    ab_copies_ = std::clamp(n, std::min(2, abFit().capacity), abFit().capacity);
}

const fruit::ABPlate* App::abPlate() {
    if (!abBlocker().empty() || ab_copies_ < 2) return nullptr;
    const void* key = doc_->supports.result.get();
    if (!ab_plate_ || key != ab_plate_for_ || ab_copies_ != ab_plate_copies_) {
        fruit::ABPlateOptions o;
        o.copies = ab_copies_;
        o.model = doc_->name;
        o.tips_per_copy = static_cast<int>(doc_->supports.result->tips);
        try {
            ab_plate_ = std::make_shared<const fruit::ABPlate>(
                fruit::makeABPlate(doc_->placed(), doc_->supports.result->mesh, printer_, o));
        } catch (const std::exception& e) {
            log::error("A/B plate: " + std::string(e.what()));
            ab_plate_.reset();
        }
        ab_plate_for_ = key;
        ab_plate_copies_ = ab_copies_;
    }
    return ab_plate_.get();
}

void App::saveABFiles() {
    if (!abBlocker().empty() || !doc_) return;
    const char* docs = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    const std::string start = (std::filesystem::path(docs ? docs : ".") / (doc_->name + " AB_A.stl")).string();
    platform::saveFileDialog(window_, {{"STL", "stl"}}, start, [this](const std::string& path) {
        if (!path.empty()) saveABTo(path);
    });
}

void App::saveABTo(const std::string& path_a) {
    if (const std::string why = abBlocker(); !why.empty()) {
        showError("Couldn't save the A/B test", why);
        return;
    }
    const fruit::ABPlate* p = abPlate();
    if (!p) {
        showError("Couldn't save the A/B test", "The copies don't fit on the plate.");
        return;
    }
    const std::string path_b = abFileB(path_a);
    const std::filesystem::path dir = abDir();
    try {
        fruit::writeStl(path_a, p->supported);
        fruit::writeStl(path_b, p->bare);
        keepABTest(p->manifest, (dir / "ab.json").string(), (dir / "ab.results.csv").string());
        ABRecord r;
        r.model = doc_->name;
        r.resin = doc_->supports.choices.resin;
        r.file_a = path_a;
        r.file_b = path_b;
        r.copies = ab_copies_;
        saveABRecord((dir / "test.json").string(), r);
        ab_record_ = r;
        log::info("saved the A/B test of " + r.model + " (" + std::to_string(r.copies) + " copies) to " + path_a +
                  " and " + path_b);
    } catch (const std::exception& e) {
        showError("Couldn't save the A/B test", e.what());
    }
}

void App::openABResults() {
    screen_ = Screen::ABResults;
    ab_manifest_ = nullptr;
    ab_scores_.clear();
    ab_summary_ = fruit::ABSummary{};
    ++ab_scores_rev_;
    if (ab_record_.copies == 0) return;  // the page offers to set one up
    const std::filesystem::path dir = abDir();
    try {
        std::ifstream in(dir / "ab.json");
        if (!in) throw std::runtime_error("Its manifest (ab.json) isn't in FruitSlicer's folder any more.");
        ab_manifest_ = nlohmann::json::parse(in);
        ab_scores_ = fruit::loadABResults((dir / "ab.json").string(), (dir / "ab.results.csv").string());
        ab_summary_ = fruit::summarizeAB(ab_manifest_, ab_scores_);
        ab_selected_ = ab_scores_.empty() ? 0 : ab_scores_.front().id;
        for (const auto& c : ab_scores_)  // the first not scored yet
            if (!c.recorded) {
                ab_selected_ = c.id;
                break;
            }
    } catch (const std::exception& e) {
        ab_manifest_ = nullptr;
        ab_scores_.clear();
        showError("Couldn't read the A/B test's scores", e.what());
    }
}

void App::setABScore(int id, Outcome o, int scar, double removal_s, const std::string& notes) {
    if (ab_manifest_.is_null()) return;
    std::vector<fruit::ABCopyResult> next = ab_scores_;
    bool found = false;
    for (auto& c : next) {
        if (c.id != id) continue;
        found = true;
        const bool printed = o == Outcome::Held || o == Outcome::Partly;
        c.recorded = o != Outcome::None;
        c.ok = o == Outcome::Held;
        c.partial = o == Outcome::Partly;
        c.scar = printed ? std::clamp(scar, 0, 5) : 0;  // a failed copy leaves nothing to mark or clean
        c.removal_s = printed && removal_s >= 0 ? removal_s : -1;
        c.notes = notes;
    }
    if (!found) return;
    const std::filesystem::path dir = abDir();
    try {
        writeWhole((dir / "ab.results.csv").string(), fruit::blindABCsv(ab_manifest_, next));
    } catch (const std::exception& e) {
        showError("Couldn't save the score", e.what());
        return;
    }
    ab_scores_ = std::move(next);
    ab_summary_ = fruit::summarizeAB(ab_manifest_, ab_scores_);
    ++ab_scores_rev_;
    ab_record_.scored = 0;
    for (const auto& c : ab_scores_) ab_record_.scored += c.recorded ? 1 : 0;
    try {
        saveABRecord((dir / "test.json").string(), ab_record_);
    } catch (const std::exception& e) {
        log::error("A/B record: " + std::string(e.what()));
    }
}

// ---- Tools: inspect and compare print files ----

void App::freeGooPictures() {
    if (!goo_inspected_) return;
    if (goo_inspected_->small_tex) Renderer::freeTexture(goo_inspected_->small_tex);
    if (goo_inspected_->big_tex) Renderer::freeTexture(goo_inspected_->big_tex);
    goo_inspected_->small_tex = goo_inspected_->big_tex = 0;
}

void App::inspectGoo() {
    platform::openFileDialog(window_, {{"Print files", "goo"}}, [this](const std::string& path) {
        if (!path.empty()) inspectGooFile(path);
    });
}

void App::inspectGooFile(const std::string& path) {
    screen_ = Screen::Tools;
    tools_tab_ = 0;
    auto g = std::make_shared<GooInspected>();
    try {
        g->path = path;
        g->header = fruit::readGooHeader(path);
        std::error_code ec;
        const auto bytes = std::filesystem::file_size(path, ec);
        g->summary = summarizeGoo(g->header, ec ? 0 : static_cast<uint64_t>(bytes));
    } catch (const std::exception& e) {
        showError("Couldn't read that print file", e.what());
        return;
    }
    freeGooPictures();
    if (const auto px = previewRgba(g->header.small_preview, 116, 116); !px.empty())
        g->small_tex = renderer_.uploadRgba(116, 116, px);
    if (const auto px = previewRgba(g->header.big_preview, 290, 290); !px.empty())
        g->big_tex = renderer_.uploadRgba(290, 290, px);
    goo_inspected_ = g;
    log::info("inspecting " + path);
}

void App::checkGoo() {
    if (!goo_inspected_) return;
    const std::string path = goo_inspected_->path;
    auto out = std::make_shared<fruit::GooVerifyResult>();
    jobs_.start(
        "Reading every layer back",
        [path, out](const fruit::JobControl& ctl) { *out = fruit::verifyGoo(path, ctl); },
        [this, path, out](std::exception_ptr err) {
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't read the file back", e.what());
                }
                return;
            }
            if (goo_inspected_ && goo_inspected_->path == path) goo_inspected_->check = out;
        });
}

void App::chooseGooToCompare(int side) {
    platform::openFileDialog(window_, {{"Print files", "goo"}}, [this, side](const std::string& path) {
        if (!path.empty()) setGooToCompare(side, path);
    });
}

void App::setGooToCompare(int side, const std::string& path) {
    screen_ = Screen::Tools;
    tools_tab_ = 1;
    goo_compare_[side & 1] = path;
    goo_comparison_.reset();
    compareGoos();
}

void App::compareGoos() {
    if (goo_compare_[0].empty() || goo_compare_[1].empty()) return;
    const std::string a = goo_compare_[0], b = goo_compare_[1];
    auto out = std::make_shared<fruit::GooCompareResult>();
    jobs_.start(
        "Comparing the two files",
        [a, b, out](const fruit::JobControl& ctl) {
            ctl.step("read", 0.0);
            const fruit::GooFileInfo fa = fruit::readGoo(a);
            ctl.step("read", 0.5);
            const fruit::GooFileInfo fb = fruit::readGoo(b);
            ctl.step("compare", 0.0);
            *out = fruit::compareGoo(fa, fb);
        },
        [this, a, b, out](std::exception_ptr err) {
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't compare the two files", e.what());
                }
                return;
            }
            if (goo_compare_[0] == a && goo_compare_[1] == b) goo_comparison_ = out;
        });
}

std::shared_ptr<const fruit::GooHeader> App::resinSample(const Resin& r) {
    if (r.sample_path.empty()) return nullptr;
    auto it = resin_samples_.find(r.sample_path);
    if (it == resin_samples_.end()) {
        std::shared_ptr<const fruit::GooHeader> h;
        try {
            h = loadSample(r.sample_path);
        } catch (const std::exception& e) {
            log::error("resin " + r.name + ": " + e.what());
        }
        it = resin_samples_.emplace(r.sample_path, h).first;
    }
    return it->second;
}

void App::saveOrientationPiece() {
    const char* docs = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    const std::string start = (std::filesystem::path(docs ? docs : ".") / "f.stl").string();
    platform::saveFileDialog(window_, {{"STL", "stl"}}, start, [this](const std::string& path) {
        if (!path.empty()) saveOrientationPieceTo(path);
    });
}

void App::saveOrientationPieceTo(const std::string& path) {
    try {
        gui::saveOrientationPiece(path);
        orient_piece_ = path;
        log::info("saved the F test piece to " + path);
    } catch (const std::exception& e) {
        showError("Couldn't save f.stl", e.what());
    }
}

void App::chooseOrientationSample() {
    platform::openFileDialog(window_, {{"Print files from SatelLite", "goo"}}, [this](const std::string& path) {
        if (!path.empty()) checkOrientationWith(path);
    });
}

void App::checkOrientationWith(const std::string& satellite_goo) {
    auto out = std::make_shared<OrientationCheck>();
    const fruit::PrinterProfile printer = printer_;
    orient_check_.reset();
    jobs_.start(
        "Comparing the F",
        [out, satellite_goo, printer](const fruit::JobControl& ctl) {
            *out = checkOrientation(satellite_goo, printer, ctl);
        },
        [this, out](std::exception_ptr err) {
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const fruit::Cancelled&) {
                } catch (const std::exception& e) {
                    showError("Couldn't compare the two F's", e.what());
                }
                return;
            }
            orient_check_ = std::make_shared<const OrientationCheck>(std::move(*out));
            log::info("orientation check: " + std::string(fruit::verdictText(orient_check_->verdict)));
        });
}

void App::useOrientationFix() {
    if (!orient_check_ || orient_check_->verdict == fruit::OrientationVerdict::Undetermined) return;
    PrinterSetup s = printer_setup_;
    s.orientation_confirmed = true;
    s.flip_x = orient_check_->flip_x;
    s.flip_y = orient_check_->flip_y;
    s.checked_with = std::filesystem::path(orient_check_->satellite_path).filename().string();
    setPrinterSetup(s);
    log::info(std::string("orientation confirmed; flips x ") + (s.flip_x ? "yes" : "no") + ", y " +
              (s.flip_y ? "yes" : "no"));
}

void App::setHinge(std::optional<HingeChoice> side) {
    PrinterSetup s = printer_setup_;
    s.hinge = side ? std::optional<fruit::HingeSide>(plateSide(*side)) : std::nullopt;
    setPrinterSetup(s);
}

unsigned App::orientationPicture(bool ours) {
    if (!orient_check_) return 0;
    if (orient_tex_for_ != orient_check_) {
        for (int i = 0; i < 2; ++i) {
            Renderer::freeTexture(orient_tex_[i]);
            const LayerPicture& p = i == 0 ? orient_check_->ours : orient_check_->theirs;
            std::vector<unsigned char> rgba(p.lit.size() * 4, 255);
            for (std::size_t k = 0; k < p.lit.size(); ++k) {
                // Lit white on the viewport's near-black, as the layer view shows it.
                const unsigned v = p.lit[k];
                rgba[k * 4 + 0] = static_cast<unsigned char>(0x0E + (255 - 0x0E) * v / 255);
                rgba[k * 4 + 1] = static_cast<unsigned char>(0x10 + (255 - 0x10) * v / 255);
                rgba[k * 4 + 2] = static_cast<unsigned char>(0x14 + (255 - 0x14) * v / 255);
            }
            orient_tex_[i] = p.w > 0 ? renderer_.uploadRgba(p.w, p.h, rgba) : 0;
        }
        orient_tex_for_ = orient_check_;
    }
    return orient_tex_[ours ? 0 : 1];
}

void App::ejectDrive() {
    if (!doc_ || doc_->print.drive.empty()) return;
    // The drive the file went to, in the list or, if the list hasn't caught up, as the Mac has it now.
    if (!opts_.deterministic && std::none_of(drives_.begin(), drives_.end(),
                                             [&](const platform::Volume& v) { return v.name == doc_->print.drive; }))
        drives_ = platform::removableVolumes();
    for (const auto& v : drives_)
        if (v.name == doc_->print.drive) {
            ejectDrive(v.path);
            return;
        }
    showError("Couldn't eject " + doc_->print.drive,
              std::string(thisComputer()) + " doesn't list it as a drive any more: it may be ejected already.");
}

bool App::canEject() const {
    // Not while a file is being written; the background checks give way.
    return !jobs_.busy() || checkingCollisions() || checkingRisk();
}

void App::ejectDrive(const std::string& path) {
    std::string name;
    for (const auto& v : drives_)
        if (v.path == path) name = v.name;
    if (name.empty() && !opts_.deterministic)
        for (const auto& v : platform::removableVolumes())
            if (v.path == path) name = v.name;
    if (name.empty() || !canEject()) return;
    auto error = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    jobs_.start(
        "Ejecting " + name,
        [path, error, ok](const fruit::JobControl&) { *ok = platform::ejectVolume(path, error.get()); },
        [this, name, error, ok](std::exception_ptr err) {
            if (err) {
                try {
                    std::rethrow_exception(err);
                } catch (const std::exception& e) {
                    *error = e.what();
                }
            }
            if (!*ok) {
                showError("Couldn't eject " + name, *error);
                return;
            }
            log::info("ejected " + name);
            if (doc_ && doc_->print.drive == name) doc_->print.drive.clear();
            drives_checked_ = -1;  // read the list again
        });
}

void App::revealSaved() {
    if (doc_ && doc_->print.saved) platform::revealFile(doc_->print.saved->path);
}

void App::dismissSaved() {
    if (doc_) doc_->print.saved.reset();
}

void App::exportStl(bool supports_only) {
    if (!doc_ || !doc_->supports.result) return;
    const std::string name = doc_->name + (supports_only ? " supports.stl" : " with supports.stl");
    const char* docs = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    const std::string start = (std::filesystem::path(docs ? docs : ".") / name).string();
    platform::saveFileDialog(window_, {{"STL", "stl"}}, start, [this, supports_only](const std::string& path) {
        if (!path.empty()) exportStlTo(path, supports_only);
    });
}

void App::exportStlTo(const std::string& path, bool supports_only) {
    if (!doc_ || !doc_->supports.result) return;
    auto supports = doc_->supports.result;
    auto placed = std::make_shared<const fruit::TriangleMesh>(doc_->placed());
    const std::string name = std::filesystem::path(path).filename().string();
    jobs_.start(
        "Exporting " + name,
        [supports, placed, path, supports_only](const fruit::JobControl&) {
            fruit::TriangleMesh m = supports_only ? fruit::TriangleMesh{} : *placed;
            m.append(supports->mesh);
            fruit::writeStl(path, m);
        },
        [this, name](std::exception_ptr err) {
            if (!err) {
                log::info("exported " + name);
                return;
            }
            try {
                std::rethrow_exception(err);
            } catch (const std::exception& e) {
                showError("Couldn't export " + name, e.what());
            }
        });
}

void App::setLayer(int index) {
    if (!doc_ || !doc_->layers.result) return;
    const int n = static_cast<int>(doc_->layers.result->layers->size());
    doc_->layers.current = std::clamp(index, 0, std::max(0, n - 1));
}

void App::setShowBelow(bool show) {
    if (doc_) doc_->layers.show_below = show;
}

unsigned App::layerPicture(int max_w, int max_h, const LayerImage** image) {
    if (image) *image = nullptr;
    if (!doc_ || !doc_->layers.result) return 0;
    const auto& res = doc_->layers.result;
    const int index = doc_->layers.current >= 0 ? doc_->layers.current : static_cast<int>(res->biggest);
    const bool below = doc_->layers.show_below;
    // With "Show risk": what may not print in its colours (once the print has been replayed).
    const RiskReport* replay = layers_risk_ ? risk() : nullptr;
    // Painted by what the Risk view paints (-1: not painted).
    const int heat_of = replay ? static_cast<int>(risk_heat_of_) : -1;
    if (layer_tex_ && layer_tex_result_ == res && layer_tex_index_ == index && layer_tex_below_ == below &&
        layer_tex_w_ == max_w && layer_tex_h_ == max_h && layer_tex_risk_.get() == replay && layer_tex_heat_ == heat_of) {
        if (image) *image = &layer_image_;
        return layer_tex_;
    }
    // A few millimetres around the print, drawn at the printer's pixel shape.
    fruit::BBox3 crop = res->bounds;
    crop.min = crop.min - fruit::Vec3{3, 3, 0};
    crop.max = crop.max + fruit::Vec3{3, 3, 0};
    layer_image_ = drawLayer(*res->layers, static_cast<std::size_t>(index), crop, max_w, max_h, printer_, below);
    // The replay's layers start at the model's first; the height correction's copies of it come before.
    RiskLayerHeat heat;
    if (replay && replay->result) {
        const int at = std::max(0, index - static_cast<int>(res->base_layers));
        heat = heatRiskLayer(*replay->result, at, layer_image_, static_cast<HeatOf>(heat_of));
    }
    std::vector<unsigned char> rgba(layer_image_.lit.size() * 4, 0);
    for (std::size_t i = 0; i < layer_image_.lit.size(); ++i) {
        const unsigned lit = layer_image_.lit[i];
        const unsigned under = layer_image_.below.empty() ? 0 : layer_image_.below[i];
        // Lit pixels white; the layer below, where this one is dark, in dim blue-grey.
        unsigned c[3] = {lit + (255 - lit) * under * 0x48 / (255 * 255), lit + (255 - lit) * under * 0x52 / (255 * 255),
                         lit + (255 - lit) * under * 0x66 / (255 * 255)};
        // The heatmap: the lit part in its step's colour, the warmest on top; what is fine stays white.
        if (heat.any && lit > 0)
            for (int st = kHeatSteps - 1; st >= 1; --st) {
                const auto& cover = heat.cover[static_cast<std::size_t>(st)];
                if (cover.empty() || cover[i] == 0) continue;
                const unsigned part = std::min<unsigned>(cover[i], lit);
                const unsigned rgb = heatStepColour(st);
                const unsigned tone[3] = {(rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255};
                for (int k = 0; k < 3; ++k) c[k] -= std::min(c[k], part * (255 - tone[k]) / 255);
                break;
            }
        for (int k = 0; k < 3; ++k) rgba[i * 4 + static_cast<std::size_t>(k)] = static_cast<unsigned char>(std::min(255u, c[k]));
        rgba[i * 4 + 3] = 255;
    }
    Renderer::freeTexture(layer_tex_);
    layer_tex_ = renderer_.uploadRgba(layer_image_.w, layer_image_.h, rgba);
    layer_tex_result_ = res;
    layer_tex_index_ = index;
    layer_tex_below_ = below;
    layer_tex_risk_ = replay ? risk_report_ : nullptr;
    layer_tex_heat_ = heat_of;
    layer_tex_w_ = max_w;
    layer_tex_h_ = max_h;
    if (image) *image = &layer_image_;
    return layer_tex_;
}

void App::freePictures() {
    for (unsigned t : pictures_) Renderer::freeTexture(t);
    pictures_.clear();
    pictures_for_.reset();
}

unsigned App::orientPicture(int option) {
    if (!doc_ || !doc_->orient().results) return 0;
    const auto& res = doc_->orient().results;
    if (pictures_for_ != res) {
        freePictures();
        for (const OrientOption& op : res->options)
            pictures_.push_back(renderer_.uploadMask(op.below.w, op.below.h, op.below.alpha, 0xA9B1BE));
        pictures_.push_back(renderer_.uploadMask(res->now.below.w, res->now.below.h, res->now.below.alpha, 0xA9B1BE));
        pictures_for_ = res;
    }
    if (option < 0) return pictures_.back();
    return option < static_cast<int>(pictures_.size()) - 1 ? pictures_[static_cast<std::size_t>(option)] : 0;
}

void App::undo() {
    if (doc_ && doc_->canUndo()) doc_->undo();
}

void App::redo() {
    if (doc_ && doc_->canRedo()) doc_->redo();
}

void App::rail() {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, col::Rail);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6, 12));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 4));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0);
    ImGui::BeginChild("rail", ImVec2(76, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
    dl->AddLine(ImVec2(wp.x + ws.x - 1, wp.y), ImVec2(wp.x + ws.x - 1, wp.y + ws.y), col::Border);
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("logo", ImVec2(64, 44))) screen_ = Screen::Home;
        icon::logo(dl, ImVec2(p.x + 18, p.y + 8), 28);
    }
    ImGui::Dummy(ImVec2(0, 4));
    if (railItem("rail_home", "Home", icon::home, screen_ == Screen::Home)) screen_ = Screen::Home;
    if (railItem("rail_job", "Job", icon::cube, screen_ == Screen::Job)) screen_ = Screen::Job;
    const bool calibrating =
        screen_ == Screen::Calibrate || screen_ == Screen::OrientationCheck || screen_ == Screen::Printer ||
        screen_ == Screen::Plate || screen_ == Screen::Score || screen_ == Screen::Fit || screen_ == Screen::ABSetup ||
        screen_ == Screen::ABResults;
    if (railItem("rail_calibrate", "Calibrate", icon::target, calibrating)) screen_ = Screen::Calibrate;
    if (railItem("rail_resins", "Resins", icon::droplet, screen_ == Screen::Resins)) {
        if (screen_ != Screen::Resins) resin_selected_ = newJobResin().id;
        screen_ = Screen::Resins;
    }
    if (railItem("rail_tools", "Tools", icon::wrench, screen_ == Screen::Tools)) screen_ = Screen::Tools;
    // Settings at the bottom; About opens from it.
    ImGui::SetCursorPosY(ImGui::GetWindowHeight() - 56 - 12);
    if (railItem("rail_settings", "Settings", icon::gear, screen_ == Screen::Settings || screen_ == Screen::About))
        screen_ = Screen::Settings;
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
}

void App::errorDialog() {
    if (error_open_) {
        ImGui::OpenPopup("error");
        error_open_ = false;
    }
    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(ImVec2(center.x, center.y * 0.6f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(520, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24, 22));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, col::Panel);
    ImGui::PushStyleColor(ImGuiCol_Border, col::BorderStrong);
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(5, 6, 8, 184));
    if (ImGui::BeginPopupModal("error", nullptr,
                               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        dl->AddCircleFilled(ImVec2(p.x + 18, p.y + 18), 18, col::ErrorBg);
        icon::cross(dl, ImVec2(p.x + 8, p.y + 8), 20, col::Error);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 50);
        ImGui::BeginGroup();
        text(error_title_.c_str(), fonts().bold, size::DialogTitle, col::Text);
        ImGui::Dummy(ImVec2(0, 2));
        text(error_message_.c_str(), fonts().regular, size::Body, col::TextSecondary, true);
        ImGui::EndGroup();
        ImGui::Dummy(ImVec2(0, 10));
        const float bw = 90;
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - bw - 24);
        if (primaryButton("Close", ImVec2(bw, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);
}

// Keyboard shortcuts that work anywhere (listed in the shortcuts dialog).
// ImGuiMod_Ctrl is the Command key on macOS.
void App::keys() {
    // Dialogs handle their own keys; nothing reaches the job behind them.
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) return;
    const ImGuiInputFlags global = ImGuiInputFlags_RouteGlobal;
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_O, global)) openDialog();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_O, global)) addPartDialog();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_S, global)) saveJob();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_S, global)) saveJobAs();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Q, global)) requestQuit();
    // While editing tips, undo and redo work on the tip edits only.
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Z, global)) {
        if (tip_editing_) undoTipChange();
        else undo();
    }
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z, global)) {
        if (tip_editing_) redoTipChange();
        else redo();
    }
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Slash, global)) shortcuts_open_ = !shortcuts_open_;
    // ⌘↩: the Job panel's main button (Make supports, Slice…).
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Enter, global) && doc_ && screen_ == Screen::Job &&
        (!jobs_.busy() || checkingCollisions() || checkingRisk() || countingTips() || makingSupportsAhead() ||
         warmingTipEdits())) {
        const MainButton mb = mainButton(doc_.get());
        if (mb.enabled && (mb.action == MainAction::MakeSupports || mb.action == MainAction::RemakeSupports))
            supportsNow();
        else if (mb.enabled && mb.action == MainAction::Slice)
            slice();
        else if (mb.enabled && mb.action == MainAction::ShowLayers)
            goToStep(Step::Layers);
    }
    const ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput || io.KeyCtrl || io.KeyAlt || io.KeySuper) return;
    if (screen_ == Screen::Job && step_ == Step::Supports && !tip_editing_ && doc_ && ImGui::IsKeyPressed(ImGuiKey_Z, false))
        drawZones();
    if (screen_ == Screen::Job && step_ == Step::Supports && tip_editing_ && doc_) {
        const int sel = doc_->supports.selected_tip;
        if (ImGui::IsKeyPressed(ImGuiKey_V, false)) tip_tool_ = TipTool::Select;
        if (ImGui::IsKeyPressed(ImGuiKey_A, false)) tip_tool_ = TipTool::Add;
        if (ImGui::IsKeyPressed(ImGuiKey_Z, false)) tip_tool_ = TipTool::Zone;
        if (sel >= 0 && (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false)))
            deleteTip(sel);
        if (tip_tool_ == TipTool::Zone &&
            (ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false) || ImGui::IsKeyPressed(ImGuiKey_RightBracket, false))) {
            const double step = ImGui::IsKeyPressed(ImGuiKey_RightBracket, false) ? 0.5 : -0.5;
            zone_across_ = std::clamp(zone_across_ + step, 1.0, 12.0);
            if (zone_picked_ >= 0 && zone_picked_ < static_cast<int>(doc_->supports.edits.size())) {
                const TipEdit& e = doc_->supports.edits[static_cast<std::size_t>(zone_picked_)];
                changeZone(zone_picked_, 2 * e.radius + step, e.through, e.supports_too);
            }
        } else if (sel >= 0 && doc_->supports.result &&
            (ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false) || ImGui::IsKeyPressed(ImGuiKey_RightBracket, false))) {
            static const double sizes[] = {0.2, 0.3, 0.4, 0.6};
            const fruit::SupportPoint* p = shownTip(sel);
            const double d = p ? p->tip_diameter : 0.4;
            int c = 0;
            for (int i = 1; i < 4; ++i)
                if (std::abs(sizes[i] - d) < std::abs(sizes[c] - d)) c = i;
            c = std::clamp(c + (ImGui::IsKeyPressed(ImGuiKey_RightBracket, false) ? 1 : -1), 0, 3);
            resizeTip(sel, sizes[c]);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            if (sel >= 0) selectTip(-1);
            else editTips(false);
        }
        return;
    }
    if (screen_ == Screen::Job && step_ == Step::Supports && advanced_open_) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) advanced_open_ = false;
        return;
    }
    if (screen_ == Screen::Job && (slicing_open_ || layer_height_open_)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            if (layer_height_open_) showLayerHeight(false);
            else showSlicing(false);
        }
        return;
    }
    if (screen_ == Screen::Job && step_ == Step::Supports && raft_open_) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            if (raft_prompt_) cancelRaftPrompt();
            else showRaft(false);
        }
        return;
    }
    if (screen_ == Screen::Job && inLayersMode(step_) && doc_ && doc_->layersFresh()) {
        const int now = doc_->layers.current >= 0 ? doc_->layers.current : static_cast<int>(doc_->layers.result->biggest);
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) setLayer(now + 1);
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) setLayer(now - 1);
        if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) setLayer(now + 10);
        if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) setLayer(now - 10);
        if (ImGui::IsKeyPressed(ImGuiKey_Home, false)) setLayer(0);
        if (ImGui::IsKeyPressed(ImGuiKey_End, false)) setLayer(1 << 30);
        return;
    }
    if (handlesShown()) {
        // Escape lets go of a handle, putting it back; the arrows move the
        // model 1 mm (⇧: 10 mm) across the plate.
        if (placing() && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) cancelPlacing();
        if (!placing() && !io.NavVisible) {  // not while the arrows move between buttons
            const double mm = io.KeyShift ? 10.0 : 1.0;
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) nudge(-mm, 0);
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) nudge(mm, 0);
            if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) nudge(0, mm);
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) nudge(0, -mm);
        }
    }
    if (screen_ == Screen::Job) {
        if (ImGui::IsKeyPressed(ImGuiKey_1, false)) setView(ViewPreset::Front);
        if (ImGui::IsKeyPressed(ImGuiKey_2, false)) setView(ViewPreset::Side);
        if (ImGui::IsKeyPressed(ImGuiKey_3, false)) setView(ViewPreset::Below);
        if (ImGui::IsKeyPressed(ImGuiKey_4, false)) setView(ViewPreset::Angled);
        if (ImGui::IsKeyPressed(ImGuiKey_F, false)) fitView();
        if (ImGui::IsKeyPressed(ImGuiKey_5, false)) {  // from the top
            const Camera before = camera_;
            camera_.lookFrom({0, 0, 1});
            viewChanged();
            glideFrom(before);
        }
        // The tools around the view, by their first letters.
        if (doc_ && !inLayersMode(step_) && !io.KeyShift) {
            if (ImGui::IsKeyPressed(ImGuiKey_P, false)) openTool(Tool::OnPlate);
            if (ImGui::IsKeyPressed(ImGuiKey_M, false)) openTool(Tool::Move);
            if (ImGui::IsKeyPressed(ImGuiKey_R, false)) openTool(Tool::Rotate);
            if (ImGui::IsKeyPressed(ImGuiKey_S, false)) openTool(Tool::Scale);
            if (ImGui::IsKeyPressed(ImGuiKey_T, false)) openTool(Tool::Supports);
            if (ImGui::IsKeyPressed(ImGuiKey_H, false) || ImGui::IsKeyPressed(ImGuiKey_D, false)) openTool(Tool::Hollow);
            // The newer tools, where their first letter was free: mIrror, Arrange, measUre, Label,
            // comBine (a boolean), Cut and merGe. Duplicate, Split and Repair have none.
            if (ImGui::IsKeyPressed(ImGuiKey_I, false)) openTool(Tool::Mirror);
            if (ImGui::IsKeyPressed(ImGuiKey_A, false)) openTool(Tool::Arrange);
            if (ImGui::IsKeyPressed(ImGuiKey_U, false)) openTool(Tool::Measure);
            if (ImGui::IsKeyPressed(ImGuiKey_L, false)) openTool(Tool::Label);
            if (ImGui::IsKeyPressed(ImGuiKey_B, false)) openTool(Tool::Combine);
            if (ImGui::IsKeyPressed(ImGuiKey_C, false)) openTool(Tool::Cut);
            if (ImGui::IsKeyPressed(ImGuiKey_G, false)) openTool(Tool::Merge);
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !placing()) {
                // Measuring, the first Esc starts again; the next closes the panel.
                if (tool_panel_ && tool() == Tool::Measure && measureShown()) measure_.clear();
                else tool_panel_ = false;
            }
        }
    }
    if (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_Slash, false)) shortcuts_open_ = true;  // "?"
}

void App::frame() {
    camera_.tick(static_cast<double>(SDL_GetTicksNS()) / 1e9);  // the view's glide, if it is gliding
    maintain();
    if (!placing()) startCollisionCheck();  // with several parts: do they overlap? (after the work above)
    if (!placing()) startSupportsAhead();   // on the Supports step: the supports, made before they are asked for
    if (!placing()) startTipCounts();       // on the Supports step: how many tips at each stop? (after those)
    if (!placing()) startRiskCheck();       // with supports: what may not print? (after all of it)
    if (!placing()) startTipEditWarm();     // while tips are edited: what the first edit can keep
    // Scripted captures keep the drive list they set up: the machine's own
    // drives would change the pictures.
    // In the Layers place, where the print file is saved (Layers and Print are one place now).
    if (screen_ == Screen::Job && inLayersMode(step_) && !opts_.deterministic) {
        const double now = static_cast<double>(SDL_GetTicks()) / 1000.0;
        if (drives_checked_ < 0 || now - drives_checked_ > 2.0) {
            drives_checked_ = now;
            std::vector<platform::Volume> found = platform::removableVolumes();
            const std::string chosen = drive_choice_ >= 0 && drive_choice_ < static_cast<int>(drives_.size())
                                           ? drives_[static_cast<std::size_t>(drive_choice_)].path
                                           : std::string();
            int plugged_in = -1;  // a drive that wasn't there before
            for (std::size_t i = 0; i < found.size() && plugged_in < 0; ++i)
                if (std::none_of(drives_.begin(), drives_.end(),
                                 [&](const platform::Volume& v) { return v.path == found[i].path; }))
                    plugged_in = static_cast<int>(i);
            {
                // Each change in the drives found, for the log: a drive missing here can't be saved to or ejected.
                auto paths = [](const std::vector<platform::Volume>& vs) {
                    std::string out;
                    for (const platform::Volume& v : vs) out += (out.empty() ? "" : ", ") + v.name + " at " + v.path;
                    return out.empty() ? std::string("none") : out;
                };
                if (paths(found) != paths(drives_)) log::info("USB drives: " + paths(found));
            }
            drives_ = std::move(found);
            // Your choice stays (a folder too); a drive plugged in is picked
            // when .goo files go to drives (Settings).
            drive_choice_ = -1;
            for (std::size_t i = 0; i < drives_.size(); ++i)
                if (!chosen.empty() && drives_[i].path == chosen) drive_choice_ = static_cast<int>(i);
            if (plugged_in >= 0 && prefs_.goo_to_drive) drive_choice_ = plugged_in;
        }
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    ImGui::Begin("root", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
    keys();
    if (screen_ != Screen::Setup) {  // setup has its own steps down the side
        rail();
        ImGui::SameLine(0, 0);
    }
    ImGui::BeginChild("content", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    switch (screen_) {
        case Screen::Home: screens::home(*this); break;
        case Screen::Job: screens::job(*this); break;
        case Screen::Calibrate: screens::calibrate(*this); break;
        case Screen::OrientationCheck: screens::orientationCheck(*this); break;
        case Screen::Printer: screens::printer(*this); break;
        case Screen::About: screens::about(*this); break;
        case Screen::Settings: screens::settings(*this); break;
        case Screen::Setup: screens::setup(*this); break;
        case Screen::Resins: screens::resins(*this); break;
        case Screen::Plate: screens::plate(*this); break;
        case Screen::Score: screens::score(*this); break;
        case Screen::Fit: screens::fit(*this); break;
        case Screen::ABSetup: screens::abSetup(*this); break;
        case Screen::ABResults: screens::abResults(*this); break;
        case Screen::Tools: screens::tools(*this); break;
    }
    ImGui::EndChild();
    dialogs::opening(*this);
    dialogs::health(*this);
    dialogs::shortcuts(*this, shortcuts_open_);
    screens::parts::orientationQuestion(*this);
    screens::parts::replaceDialog(*this);
#if FRUIT_WIFI
    screens::parts::sendDialog(*this);
#endif
    screens::parts::unsavedDialog(*this);
    screens::parts::relinkDialog(*this);
    errorDialog();
    ImGui::End();
}

}  // namespace gui
