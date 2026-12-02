// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
// Job · Supports · editing tips by hand (canvas board "TipEdit"): add, move,
// delete, resize and pin tips, and draw no-tip zones. Every edit is listed
// and can be undone on its own.
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <string>

#include "App.h"
#include "Format.h"
#include "Theme.h"
#include "Widgets.h"
#include "screens/JobParts.h"
#include "support/CosmeticField.h"

namespace gui::screens::parts {

namespace {

const char* const kSizes[] = {"0.2", "0.3", "0.4", "0.6"};

double classDiameter(int c) {
    static const double d[] = {0.2, 0.3, 0.4, 0.6};
    return d[std::clamp(c, 0, 3)];
}

int classOf(double diameter) {
    int best = 0;
    for (int c = 1; c < 4; ++c)
        if (std::abs(classDiameter(c) - diameter) < std::abs(classDiameter(best) - diameter)) best = c;
    return best;
}

}  // namespace

// What a zone where the mouse is would take, as a card: green when every spot stays held, amber when it leaves
// the middle of it too far from a tip or takes the tip a part starts on. An estimate: the exact check runs once
// the zone is placed.
void zoneEffectCard(const App::ZoneHover& h) {
    const bool bare = h.valid && h.effect.fit_across > 0, mid_air = h.valid && h.effect.islands > 0;
    const bool warn = bare || mid_air;
    const ImU32 bg = !h.valid || h.effect.takes == 0 ? col::Panel : warn ? col::WarnBg : col::OkBg;
    const ImU32 border = !h.valid || h.effect.takes == 0 ? col::Border : warn ? col::WarnBorder : IM_COL32(0x2C, 0x6A, 0x4C, 255);
    beginCard("zone_effect", ImVec2(0, 0), 12, bg, border);
    if (!h.valid) {
        text("Move over the model to see what a zone there would take.", fonts().regular, size::Help, col::TextMuted, true);
    } else if (h.effect.takes == 0) {
        text("Takes no tips here", fonts().semibold, size::Body, col::Text);
        text("No tip faces this way within the zone: on a wall or a face with nothing under it a zone does nothing.",
             fonts().regular, size::Help, col::TextSecondary, true);
    } else {
        const std::string head = strf("Takes %zu %s", h.effect.takes, h.effect.takes == 1 ? "tip" : "tips");
        text(head.c_str(), fonts().semibold, size::Body, col::Text);
        std::string body;
        if (mid_air) body = "A part starts in mid-air here: the zone would take the tip it stands on, and it would float. Make the zone smaller, or put a tip of yours there after.";
        else if (bare)
            body = strf("The middle of it would be %.1f mm from the nearest tip left, and a tip holds about %.1f mm around it. "
                        "At %.1f mm across every spot stays held.",
                        h.effect.middle_to_tip, h.reach, h.effect.fit_across);
        else body = "Every spot around it stays held by a tip beside it (an estimate; checked once it is placed).";
        text(body.c_str(), fonts().regular, size::Help, col::TextSecondary, true);
    }
    endCard();
}

// The Zone tool's controls: for the zone picked in the list or the view, else for the next one drawn.
void zoneControls(App& app, Document& doc) {
    const std::vector<TipEdit>& edits = doc.supports.edits;
    const int picked = app.pickedZone();
    const bool have = picked >= 0 && picked < static_cast<int>(edits.size()) &&
                      edits[static_cast<std::size_t>(picked)].kind == TipEdit::Kind::Zone;
    double across = app.zoneAcross();
    bool through = app.zoneThrough(), supports_too = app.zoneSupportsToo();
    if (have) {
        const TipEdit& e = edits[static_cast<std::size_t>(picked)];
        across = 2 * e.radius, through = e.through, supports_too = e.supports_too;
    }
    const auto apply = [&](double a, bool t, bool sup) {
        if (have) {
            app.changeZone(picked, a, t, sup);
        } else {
            app.zoneAcross() = a;
            app.zoneThrough() = t;
            app.zoneSupportsToo() = sup;
        }
    };
    groupLabel(have ? "Picked zone" : "No-tip zone");
    text(have ? "Change it here, or pick another zone in the list."
              : "Click the model where no tip should go. The zone lies on the face you click, and you see what it takes first.",
         fonts().regular, size::Help, col::TextMuted, true);
    ImGui::Dummy(ImVec2(0, 6));
    float f = static_cast<float>(across);
    ImGui::SetNextItemWidth(-1);
    ImGui::SliderFloat("##zone_across", &f, 1.0f, 12.0f, "%.1f mm across");
    if (have ? ImGui::IsItemDeactivatedAfterEdit() : ImGui::IsItemEdited()) apply(f, through, supports_too);
    text("[ and ] change the size too", fonts().regular, size::Help, col::TextMuted);
    ImGui::Dummy(ImVec2(0, 6));
    groupLabel("Reaches");
    if (segmentButton("This face only", !through) && through) apply(across, false, supports_too);
    ImGui::SameLine(0, 4);
    if (segmentButton("Through the part", through) && !through) apply(across, true, supports_too);
    ImGui::Dummy(ImVec2(0, 6));
    if (radioCard("zone_supports", "No support stands here either",
                  "A support that stands on the model touches it with a small tip. Inside a zone it finds another spot.",
                  supports_too))
        apply(across, through, !supports_too);
    ImGui::Dummy(ImVec2(0, 6));
    if (!have) zoneEffectCard(app.zoneHover());
}

void tipEditPanel(App& app, Document& doc) {
    ImGui::Dummy(ImVec2(0, 6));
    if (app.tipTool() == App::TipTool::Zone) {
        zoneControls(app, doc);
    } else {
        groupLabel("Size for new tips");
        for (int c = 1; c < 4; ++c) {
            if (segmentButton((std::string(kSizes[c]) + " mm").c_str(), app.newTipClass() == c)) app.newTipClass() = c;
            if (c < 3) ImGui::SameLine(0, 4);
        }
    }
    ImGui::Dummy(ImVec2(0, 8));
    tipEditSelected(app, doc);
    ImGui::Dummy(ImVec2(0, 8));
    // Your edits, newest first.
    const auto& edits = doc.supports.edits;
    {
        const float y = ImGui::GetCursorPosY();
        groupLabel("Your edits");
        if (!edits.empty()) {
            ImGui::PushFont(fonts().semibold, size::Body);
            const float lw = ImGui::CalcTextSize("Undo all").x;
            ImGui::PopFont();
            ImGui::SetCursorPos(ImVec2(ImGui::GetCursorStartPos().x + ImGui::GetContentRegionAvail().x - lw, y - 2));
            if (linkButton("Undo all")) app.undoAllTipEdits();
        }
    }
    if (edits.empty()) {
        text("None yet. Click the model to add a tip, or select one to change it.", fonts().regular, size::Body,
             col::TextMuted, true);
    } else {
        // Those on a part off the job (removed, until undo) are left out.
        const PartFrames t = doc.frames();
        const auto shown = std::count_if(edits.begin(), edits.end(), [&](const TipEdit& e) { return t.find(e.part); });
        const float list_h = std::min(220.0f, 70.0f * static_cast<float>(shown));
        ImGui::BeginChild("edits", ImVec2(0, list_h), ImGuiChildFlags_None);
        for (int i = static_cast<int>(edits.size()) - 1; i >= 0; --i) {
            if (!t.find(edits[static_cast<std::size_t>(i)].part)) continue;
            const auto [title, detail] = describeEdit(edits[static_cast<std::size_t>(i)], t);
            ImGui::PushID(i);
            const bool zone = edits[static_cast<std::size_t>(i)].kind == TipEdit::Kind::Zone;
            beginCard("e", ImVec2(0, 0), 10, col::Panel, zone && app.pickedZone() == i ? col::Accent : col::Border);
            const float y = ImGui::GetCursorPosY();
            text(title.c_str(), fonts().semibold, size::Body, col::Text);
            text(detail.c_str(), fonts().regular, size::Help, col::TextMuted, true);
            ImGui::PushFont(fonts().semibold, size::Body);
            const float lw = ImGui::CalcTextSize("Undo").x;
            ImGui::PopFont();
            ImGui::SetCursorPos(ImVec2(ImGui::GetCursorStartPos().x + ImGui::GetContentRegionAvail().x - lw, y));
            if (linkButton("Undo")) app.undoTipEdit(i);
            endCard();
            // A zone's card picks it: its ring and size handle show in the view, and the controls above change it.
            if (zone && ImGui::IsItemClicked()) {
                app.pickedZone() = i;
                app.tipTool() = App::TipTool::Zone;
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
    }
    ImGui::Dummy(ImVec2(0, 4));
    text("Edits stay when you remake supports: the planner works around your tips and keeps its own out of the "
         "zones.",
         fonts().regular, size::Help, col::TextMuted, true);
    ImGui::Dummy(ImVec2(0, 4));
    if (primaryButton("Done", ImVec2(-1, 38))) app.editTips(false);
}

void tipEditSelected(App& app, Document& doc) {
    const SupportState& s = doc.supports;
    groupLabel("Selected tip");
    const std::vector<fruit::SupportPoint>& tips = app.shownTips();  // an edit's at once, while it is made
    if (!s.result || s.selected_tip < 0 || s.selected_tip >= static_cast<int>(tips.size())) {
        text("Click a tip to change its size, pin it or delete it. Drag it to move it.", fonts().regular, size::Body,
             col::TextSecondary, true);
        return;
    }
    const SupportResult& r = *s.result;
    const fruit::SupportPoint& p = tips[static_cast<std::size_t>(s.selected_tip)];
    const bool yours = p.category == fruit::PointCategory::Manual;
    beginCard("tip", ImVec2(0, 0), 13, col::Panel, col::Border);
    text(yours ? "Your tip" : tipKind(p).c_str(), fonts().semibold, size::Body, col::Text);
    text(yours ? "Added, moved, resized or pinned by you: kept when supports are remade." : tipWhy(p).c_str(),
         fonts().regular, size::Body, col::TextSecondary, true);
    ImGui::Dummy(ImVec2(0, 4));
    text("Size", fonts().semibold, size::Help, col::TextMuted);
    const int now = classOf(p.tip_diameter);
    for (int c = 0; c < 4; ++c) {
        if (segmentButton(kSizes[c], c == now) && c != now) app.resizeTip(s.selected_tip, classDiameter(c));
        if (c < 3) ImGui::SameLine(0, 4);
    }
    ImGui::Dummy(ImVec2(0, 2));
    // The settings of the part the tip is on (each part may have its own).
    const SupportResult::PartMade* pm = app.shownTipPart(s.selected_tip);
    keyValue("Holds", strf("%.1f mm² of layer", (pm ? pm->cfg : r.cfg).capacity.capacity(p.tip_diameter)));
    keyValue("Contact depth", strf("%.2f mm", fruit::tipPenetration(p.tip_diameter, pm ? pm->tree_cfg : r.tree_cfg)));
    keyValue("Position", strf("%.2f, %.2f, %.2f mm", p.pos.x, p.pos.y, p.pos.z));
    keyValue("Layer", thousands(static_cast<std::size_t>(std::max(0, p.layer)) + 1));
    endCard();
    ImGui::Dummy(ImVec2(0, 6));
    if (secondaryButton(yours ? "Pinned" : "Pin it", ImVec2(110, 36), !yours)) app.pinTip(s.selected_tip);
    ImGui::SameLine(0, 8);
    if (secondaryButton("Delete", ImVec2(0, 36))) app.deleteTip(s.selected_tip);
    ImGui::Dummy(ImVec2(0, 4));
    text("A pinned tip is never removed when supports are remade. Moving or resizing a tip pins it.",
         fonts().regular, size::Help, col::TextMuted, true);
}

void tipEditOverlay(App& app, Document& doc, ImVec2 origin, ImVec2 size, const float* vp) {
    const SupportState& s = doc.supports;
    if (!s.result) return;
    const std::vector<fruit::SupportPoint>& tips = app.shownTips();  // an edit's at once, while it is made
    auto project = [&](const fruit::Vec3& p, ImVec2* out) {
        const fruit::Vec3 w = p;
        const float x = vp[0] * w.x + vp[4] * w.y + vp[8] * w.z + vp[12];
        const float y = vp[1] * w.x + vp[5] * w.y + vp[9] * w.z + vp[13];
        const float c = vp[3] * w.x + vp[7] * w.y + vp[11] * w.z + vp[15];
        if (c <= 1e-4f) return false;
        *out = ImVec2(origin.x + (x / c * 0.5f + 0.5f) * size.x, origin.y + (0.5f - y / c * 0.5f) * size.y);
        return true;
    };
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const PartFrames frames = doc.frames();
    // A circle `r` mm across the plane through `c` facing `n`, seen from here, as screen points.
    const auto ringOf = [&](const fruit::Vec3& c, const fruit::Vec3& n, double r, std::vector<ImVec2>& out) {
        const fruit::Vec3 nn = fruit::normalized(n);
        const fruit::Vec3 a = fruit::normalized(std::abs(nn.z) < 0.9 ? fruit::cross(nn, fruit::Vec3{0, 0, 1})
                                                                      : fruit::cross(nn, fruit::Vec3{1, 0, 0}));
        const fruit::Vec3 b = fruit::cross(nn, a);
        out.clear();
        for (int k = 0; k < 48; ++k) {
            const double ang = 2 * 3.14159265358979323846 * k / 48;
            ImVec2 q;
            if (project(c + (a * std::cos(ang) + b * std::sin(ang)) * r + nn * 0.05, &q)) out.push_back(q);
        }
    };
    // The zones themselves are drawn on the model (App::syncScene); here, the picked one's ring and size dot.
    const std::vector<JobZone> zones = zonesFor(doc, s.edits, s.result->hollow, -1);
    const JobZone* picked = nullptr;
    for (const JobZone& z : zones)
        if (z.edit >= 0 && z.edit == app.pickedZone() && z.from == JobZone::From::Zone) picked = &z;
    static bool resizing = false;
    static double resize_radius = 0;
    std::vector<ImVec2> ring;
    ImVec2 dot{};
    bool dot_shown = false;
    fruit::Vec3 picked_n{0, 0, 1};
    if (picked) {
        picked_n = picked->z.face() ? picked->z.normal : fruit::Vec3{0, 0, 1};
        const double r = resizing ? resize_radius : picked->z.radius;
        ringOf(picked->z.center, picked_n, r, ring);
        if (ring.size() > 2) {
            dl->AddPolyline(ring.data(), static_cast<int>(ring.size()), col::Accent, 2.0f, ImDrawFlags_Closed);
            dot = ring.front();
            dot_shown = true;
            dl->AddCircleFilled(dot, 6, col::Accent, 16);
            dl->AddCircle(dot, 6, IM_COL32(0x1A, 0x12, 0x08, 255), 16, 1.5f);
        }
    }
    // Your tips, ringed in the accent colour; the selected one stronger.
    for (std::size_t i = 0; i < tips.size(); ++i) {
        if (tips[i].category != fruit::PointCategory::Manual) continue;
        ImVec2 q;
        if (project(tips[i].pos, &q)) dl->AddCircle(q, 6, col::Accent, 16, 1.5f);
    }
    if (s.selected_tip >= 0 && s.selected_tip < static_cast<int>(tips.size())) {
        ImVec2 q;
        if (project(tips[static_cast<std::size_t>(s.selected_tip)].pos, &q)) {
            dl->AddCircle(q, 9, col::Accent, 24, 2.5f);
            dl->AddCircle(q, 12, IM_COL32(0xFF, 0x8F, 0x3F, 90), 24, 2.0f);
        }
    }
    // Legend.
    {
        const ImVec2 p(origin.x + kToolPanelRight + 16, origin.y + size.y - 34);  // clear of the floating panel
        dl->AddCircleFilled(ImVec2(p.x + 6, p.y + 8), 6, IM_COL32(0x46, 0xC2, 0xCB, 80), 16);
        dl->AddCircle(ImVec2(p.x + 6, p.y + 8), 6, IM_COL32(0x46, 0xC2, 0xCB, 230), 16, 1.5f);
        ImGui::PushFont(fonts().regular, size::Help);
        dl->AddText(ImVec2(p.x + 18, p.y + 1), col::TextSecondary, "no-tip zone");
        dl->AddCircle(ImVec2(p.x + 112, p.y + 8), 6, col::Accent, 16, 1.5f);
        dl->AddText(ImVec2(p.x + 124, p.y + 1), col::TextSecondary, "yours");
        ImGui::PopFont();
    }

    // The mouse: pick, add, draw zones, drag tips.
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2 m = io.MousePos;
    const bool inside = m.x >= origin.x && m.y >= origin.y + 44 && m.x < origin.x + size.x && m.y < origin.y + size.y &&
                        ImGui::IsWindowHovered();  // not over a panel floating on the view
    auto ray = [&](fruit::Vec3* pos, fruit::Vec3* normal) {
        const float nx = 2 * (m.x - origin.x) / size.x - 1, ny = 1 - 2 * (m.y - origin.y) / size.y;
        V3 o, d;
        app.camera().ray(nx, ny, size.x / std::max(1.0f, size.y), &o, &d);
        return app.pickModel({o.x, o.y, o.z}, {d.x, d.y, d.z}, pos, normal);
    };
    // The tip nearest the mouse that can be seen: one with the model in front of it is not picked.
    auto nearestTip = [&]() {
        return pickTip(
            tips,
            [&](const fruit::Vec3& p, float* x, float* y) {
                ImVec2 q;
                if (!project(p, &q)) return false;
                *x = q.x;
                *y = q.y;
                return true;
            },
            m.x, m.y, 12, [&](const fruit::Vec3& p) { return app.hiddenFromCamera(p); });
    };
    // The picked zone's size dot: hold it and drag to resize.
    if (dot_shown && !resizing && inside && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered() &&
        (dot.x - m.x) * (dot.x - m.x) + (dot.y - m.y) * (dot.y - m.y) < 10 * 10) {
        resizing = true;
        resize_radius = picked->z.radius;
    }
    if (resizing) {
        fruit::Vec3 pos, n;
        if (picked && ray(&pos, &n)) resize_radius = std::clamp(fruit::distance(pos, picked->z.center), 0.5, 6.0);
        if (!picked || ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
            if (picked) {
                const TipEdit& e = s.edits[static_cast<std::size_t>(picked->edit)];
                app.changeZone(picked->edit, 2 * resize_radius, e.through, e.supports_too);
            }
            resizing = false;
        }
        return;  // nothing else while it is held
    }
    if (app.tipTool() != App::TipTool::Zone) app.zoneHover() = App::ZoneHover{};
    int& drag = app.draggingTip();
    if (app.tipTool() == App::TipTool::Select) {
        if (inside && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !io.KeyShift && !ImGui::IsAnyItemHovered()) {
            const int at = nearestTip();
            if (at >= 0) {
                app.selectTip(at);
                drag = at;
            }
        }
        if (drag >= 0) {
            fruit::Vec3 pos, n;
            const bool over = ray(&pos, &n);
            if (over) {
                ImVec2 q;
                if (project(pos, &q)) dl->AddCircle(q, 7, col::Accent, 16, 2.0f);
            }
            if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                if (over && io.MouseDragMaxDistanceSqr[0] >= 9) app.moveTip(drag, pos, n);
                drag = -1;
            }
        } else if (inside && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && io.MouseDragMaxDistanceSqr[0] < 9 &&
                   !ImGui::IsAnyItemHovered() && nearestTip() < 0) {
            app.selectTip(-1);
            // On a zone: pick it (its ring and size dot show, and the Zone tool's controls change it).
            fruit::Vec3 pos, n;
            if (ray(&pos, &n))
                for (const JobZone& z : zones)
                    if (z.from == JobZone::From::Zone && fruit::inZone(z.z, pos, n)) {
                        app.pickedZone() = z.edit;
                        app.tipTool() = App::TipTool::Zone;
                    }
        }
    } else if (app.tipTool() == App::TipTool::Zone) {
        // The zone as it would lie where the mouse is, and the tips it would take.
        fruit::Vec3 pos, n;
        App::ZoneHover& h = app.zoneHover();
        h = App::ZoneHover{};
        if (inside && !ImGui::IsAnyItemHovered() && ray(&pos, &n)) {
            const double across = app.zoneAcross(), reach = s.result->cfg.coverage.maxRadius();
            h.valid = true;
            h.at = pos;
            h.normal = n;
            h.reach = reach;
            h.effect = zoneEffect(tips, pos, n, across, app.zoneThrough(), reach);
            const bool warn = h.effect.fit_across > 0 || h.effect.islands > 0;
            ringOf(pos, app.zoneThrough() ? fruit::Vec3{0, 0, 1} : n, across / 2, ring);
            if (ring.size() > 2) {
                dl->AddConvexPolyFilled(ring.data(), static_cast<int>(ring.size()),
                                        warn ? IM_COL32(0xF2, 0xB8, 0x4B, 50) : IM_COL32(0x46, 0xC2, 0xCB, 50));
                dl->AddPolyline(ring.data(), static_cast<int>(ring.size()), warn ? col::Warn : IM_COL32(0x46, 0xC2, 0xCB, 255),
                                2.0f, ImDrawFlags_Closed);
            }
            fruit::CosmeticSpec::Exclusion z{pos, across / 2};
            if (!app.zoneThrough()) z.normal = n;
            for (const fruit::SupportPoint& t : tips) {
                ImVec2 q;
                if (t.category != fruit::PointCategory::Manual && fruit::inZone(z, t.pos, t.normal) && project(t.pos, &q))
                    dl->AddCircle(q, 7, col::Accent, 16, 2.0f);
            }
            // A chip beside the mouse: what it takes, and whether everything stays held.
            const std::string chip = h.effect.takes == 0 ? std::string("takes no tips")
                                     : h.effect.islands > 0 ? strf("−%zu tips · a part would float", h.effect.takes)
                                     : warn ? strf("−%zu tips · leaves a spot bare", h.effect.takes)
                                            : strf("−%zu tips · all still held", h.effect.takes);
            ImGui::PushFont(fonts().regular, size::Help);
            const ImVec2 ts = ImGui::CalcTextSize(chip.c_str());
            const ImVec2 a(m.x + 16, m.y - 30), b(a.x + ts.x + 20, a.y + ts.y + 12);
            dl->AddRectFilled(a, b, col::Panel, 14);
            dl->AddRect(a, b, warn ? col::WarnBorder : col::Border, 14);
            dl->AddText(ImVec2(a.x + 10, a.y + 6), col::Text, chip.c_str());
            ImGui::PopFont();
            if (ImGui::IsMouseReleased(ImGuiMouseButton_Left) && io.MouseDragMaxDistanceSqr[0] < 9) app.addZoneAt(pos, n);
        }
    } else if (inside && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && io.MouseDragMaxDistanceSqr[0] < 9 &&
               !ImGui::IsAnyItemHovered()) {
        fruit::Vec3 pos, n;
        if (ray(&pos, &n)) app.addTipAt(pos, n);
    }
}

}  // namespace gui::screens::parts
