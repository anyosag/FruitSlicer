// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#pragma once
// Pieces the job screen shares: panel layout, the 3D view with the tools
// around it (canvas "FruitSlicer: tools around the 3D view"), the Job panel,
// and each place's panels (defined in that place's file).

#include <imgui.h>

#include <functional>
#include <string>

#include "Navigation.h"

namespace gui {
class App;
class Document;
struct AdvancedSetting;
struct AdvancedContext;
}  // namespace gui

namespace gui::screens::parts {

// Layout. The view fills the window between the app rail and the Job panel;
// the tools float over it: the rail at its left, a tool's panel beside the
// rail, the model tools along its foot, the view cube at its top right.
inline constexpr float kTopH = 56, kStatusH = 42, kJobW = 340;
inline constexpr float kRailX = 8, kToolPanelX = 104, kToolPanelW = 300;
inline constexpr float kToolPanelRight = kToolPanelX + kToolPanelW;  // from the view's left edge
inline constexpr float kToolsBarH = 96;                              // the model tools, with their margin
inline constexpr float kCubeW = 160;
// The model tools' bar along the view's foot: where it sits and how wide its buttons are. In a narrow
// view it tightens, and it keeps clear of the axes at the view's bottom left.
struct ToolsBar {
    ImVec2 pos;
    float w = 0, button_w = 68, gap = 10;
};
ToolsBar toolsBarLayout(ImVec2 origin, ImVec2 size);

// A structural panel: square, one background; item spacing set inside only.
// `scroll`: it scrolls, with a bar, when what is in it is taller.
void beginPanel(const char* id, ImVec2 size, ImU32 bg, ImVec2 padding, bool scroll = false);
void endPanel();
void edge(bool right, bool bottom);  // a border on the current window's right or bottom
void tooltip(const char* s);         // for the item just drawn, also when disabled

// A card floating over the 3D view (the rail, a tool's panel, the model
// tools): rounded, bordered, as tall as what is in it up to `max_h`, then it
// scrolls.
void beginFloat(const char* id, ImVec2 pos, float w, float max_h = 0, ImVec2 padding = ImVec2(16, 16));
void endFloat();

// The 3D view. `hint`, when given, is a line of help in a pill along its
// top; `overlay` draws on top (gets the view's column-major
// view-projection matrix).
using Overlay = std::function<void(ImVec2 origin, ImVec2 size, const float* view_proj)>;
void viewport3d(App& app, ImVec2 size, const char* hint = nullptr, const Overlay& overlay = {});

// Everything floating over the view in Prepare: the tool rail (or, while
// editing tips, the tip tools), the open tool's panel, the view cube, the
// model tools, the pills along the top, and Orient's results.
void workspaceOverlay(App& app, Document* doc, ImVec2 origin, ImVec2 size, const float* view_proj);
// The Job panel at the right in Prepare: printer and resin, the parts, the
// checks and hollows, and the main button (Make supports, Slice…).
void jobPanel(App& app, float h);
// Its Parts section: each part on and off the plate (a click selects one),
// removing one, and adding another (PartsList.cpp).
void partsList(App& app, Document* doc);
// The 3D view's part of it: a click on a part selects it, when there are
// several and no tool takes the click (PartsList.cpp).
void partsPick(App& app, Document& doc, ImVec2 origin, ImVec2 size);
// A part's menu (Duplicate, More copies…, Remove), when one was asked for:
// drawn over the view, opened where the double-click or right-click was.
void partMenu(App& app, Document& doc);
// A tool's title, with the selected part's name (cut short) when there are
// several and the tool acts on that one: "Move · bracket 2".
std::string toolTitleFor(const Document& doc, const char* title, bool on_part);

// A row of the Job panel's Checks: a mark, a title and a line under it.
enum class Tick { Ok, Warn, Error, Todo };
void checkLine(const char* id, Tick t, const char* title, const std::string& detail);

// What may not print (Risk.h, RiskParts.cpp): the row in the Checks with its
// list of places; the Risk view's legend, and its marks and the picked
// place's card over the 3D view; the status bar's chip; and the row under
// Layers' "Before you save".
void riskChecks(App& app, Document& doc);
// The Risk view's legend from `at` (what the colours mean, or that the
// replay is not done yet); its size.
ImVec2 riskLegend(App& app, ImVec2 at);
// The heatmap's steps, `w` wide from `at`, side by side in their colours (the
// first, fine, in `fine`, 0xRRGGBB: as the picture shows it), the chance each
// starts at over the lines between them and their names under them; how tall.
inline constexpr float kHeatScaleW = 400;
float heatScale(ImDrawList* dl, ImVec2 at, float w, unsigned fine);
void riskOverlay(App& app, Document& doc, ImVec2 origin, ImVec2 size, const float* view_proj);
void riskChip(App& app);
void riskBeforeSave(App& app);

// Supports: the tool's panel, the checks and problems (in the Job panel),
// the view's marks, and the pill choosing what the view shows.
void supportsPanel(App& app, Document& doc);
void supportsFooter(App& app, Document& doc);  // Edit tips by hand and Advanced settings
void supportChecks(App& app, Document& doc);
void supportsOverlay(App& app, Document& doc, ImVec2 origin, ImVec2 size, const float* view_proj);
void supportsViewPill(App& app, Document& doc);
// Where Supports' banner (out of date, doesn't fit) sits over the view; false
// when none shows.
bool supportsBanner(App& app, const Document& doc, ImVec2 origin, ImVec2 size, ImVec2* min, ImVec2* max);
// Editing tips by hand: the panel (with the selected tip) and the view's marks.
void tipEditPanel(App& app, Document& doc);
void tipEditSelected(App& app, Document& doc);
void tipEditOverlay(App& app, Document& doc, ImVec2 origin, ImVec2 size, const float* view_proj);
// The handles that place the model (Move, and Rotate): arrows that move it,
// rings that turn it; the plate's edge red while it doesn't fit.
void placeOverlay(App& app, Document& doc, ImVec2 origin, ImVec2 size, const float* view_proj);
// What a place needs before it can do its work, and the way there.
void needCard(App& app, Document& doc, Need need, ImVec2 size);
// The advanced settings page.
void supportsAdvanced(App& app, Document& doc, ImVec2 size);
void supportsRaft(App& app, Document& doc, ImVec2 size);
// Slicing settings and the Layer height page, as sheets over the job.
void slicingSettings(App& app, Document& doc, ImVec2 size);
void layerHeight(App& app, Document& doc, ImVec2 size);
// The advanced page's pieces the Resins page uses too: a row's fields, each
// change going to `set` with the field's key; and the badge saying where a
// value comes from.
using AdvancedSet = std::function<void(const char* key, double value)>;
float advancedValueWidth(const AdvancedSetting& s, const AdvancedContext& x);
void advancedValue(const AdvancedSetting& s, const AdvancedContext& x, float row_y, const AdvancedSet& set);
enum class SourceBadge { Default, Borrowed, Assumption, Measured, Yours, File };
inline constexpr float kSourceBadgeW = 84;
void sourceBadge(SourceBadge b, float w = kSourceBadgeW);

// Layers mode: the layers with this print's side panel; the side panel
// alone; the "saved" page, for the file just written.
void layersMode(App& app, Document& doc, ImVec2 size);
void printSide(App& app, Document& doc, float h);
void savedView(App& app, Document& doc, ImVec2 size);
bool showingSaved(const Document& doc);
// Dialogs, drawn with the other dialogs.
void orientationQuestion(App& app);  // "save before checking the image orientation?"
void replaceDialog(App& app);        // "Replace … on …?" (a file of that name is on the drive)
void sendDialog(App& app);           // "Send to the printer" over Wi-Fi
void unsavedDialog(App& app);        // "Save … before closing?"
void relinkDialog(App& app);         // "Where is … now?"

// Rotate: the search, how it sits now, the sides people see; the results.
void orientPanel(App& app, Document& doc);
void orientResults(App& app, Document& doc, ImVec2 size);
// Arrange's picker: the layouts found, four across (PartsToolPanels.cpp).
void layoutResults(App& app, Document& doc, ImVec2 size);
// Mirror and Measure: each tool's panel, and Measure's marks in the view (the
// points, the line between them, and the clicks that pick them).
void mirrorPanel(App& app, Document& doc);
void measurePanel(App& app, Document& doc);
void measureOverlay(App& app, Document& doc, ImVec2 origin, ImVec2 size, const float* view_proj);
// On plate: the panel's body (the part's largest flat faces, to lay one on the plate), and the
// face under the mouse lit in the view (OnPlateTool.cpp).
void onPlateBody(App& app, Document& doc);
void onPlateOverlay(App& app, Document& doc, ImVec2 origin, ImVec2 size, const float* view_proj);
// Duplicate, Arrange, Split and Merge: each tool's panel, and the buttons
// pinned at the foot of it (PartsToolPanels.cpp). `parts_tool_footer` is the
// height to leave for them.
void duplicatePanel(App& app, Document& doc);
void arrangePanel(App& app, Document& doc);
void splitPanel(App& app, Document& doc);
void mergePanel(App& app, Document& doc);
void partsToolFooter(App& app, Document& doc, Tool t);
float partsToolFooterHeight(Tool t);
// The Job panel's Collisions tab (CollisionsTab.cpp), and its one-line verdict for the Checks tab.
void collisionsTab(App& app, Document* doc);
// Cut, Label and Combine (ShapeToolPanels.cpp): each tool's panel; the button that applies it, pinned under
// the panel (with what the last try came to, and progress and Cancel while it works); a line of help for the
// view's top; and the marks in the view (the plane, the letters' outline, the tags A and B).
void cutPanel(App& app, Document& doc);
void labelPanel(App& app, Document& doc);
void combinePanel(App& app, Document& doc);
void shapeApplyArea(App& app, Document& doc, Tool t);
const char* shapeHint(App& app, const Document& doc);
void shapeOverlay(App& app, Document& doc, Tool t, ImVec2 origin, ImVec2 size, const float* view_proj);
// Hollow: the tool's panel, what prints after it (in the Job panel), and the
// view's marks (holes, and placing holes by hand).
void hollowPanel(App& app, Document& doc);
void hollowApplyArea(App& app, Document& doc);  // the button that applies it, pinned under the panel
void hollowOutcomesList(App& app, Document& doc);
void hollowOverlay(App& app, Document& doc, ImVec2 origin, ImVec2 size, const float* view_proj);
// Where the Hollow screen's cut is: its axis, a slider for where, and Flip (in the view's top bar).
void hollowCutControls(App& app);

}  // namespace gui::screens::parts
