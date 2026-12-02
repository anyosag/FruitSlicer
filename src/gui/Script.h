// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#pragma once
// Scripted runs for screenshots and UI tests. A script is JSON:
//
//   {"size": [1440, 900], "scale": 1,
//    "steps": [{"screen": "home"}, {"shot": "home"},
//              {"open": "@demo"}, {"wait": "jobs"}, {"view": "angled"}, {"shot": "model"}]}
//
// Steps drive the app through the same commands its buttons use:
//   {"open": path | "@demo" | "@demo-big" | "@demo-bar" | "@demo-3mf" | "@demo-job"}  built-in test models, a saved job
//     ("@demo-hollow": a ball with a sealed hollow; "@demo-block": a plain 40 × 24 × 14 mm block; "@demo-shelf": a block with a
//     shelf on one thin rib; "@demo-worn", "@demo-open", "@demo-loose": faulty
//     meshes for the repair) {"show_patch": true} turns the view to the biggest patch
//   {"add_part": path | "@demo"…} another model beside the others (then "health", as for open)
//   {"select_part": n} {"remove_part": n} (1-based, in the Parts list's order)
//   {"select_at": [x, y, z, dx, dy, dz]} selects the part that ray meets, as a click on it in the view
//   {"save_job": path | "@demo"} {"unsaved": "save" | "discard" | "cancel"}
//   {"relink": "copy" | "cancel" | path | "@demo"} {"remove": path | "@demo"} (test set-up)
//   {"wait": "jobs"}            finish background work
//   {"busy": name} {"cancel_job": true}  a stand-in job that runs (its progress card shows) until cancelled
//   {"health": "full" | "largest" | "custom" (+ "percent") | "inches" | "place" | "cancel"}
//   {"scale": percent} {"rotate": [x, y, z]} {"sits": "raised" | "flat"} {"fit": true}
//   {"lay_face": n} lay the selected part's n-th largest flat face (1-based) on the plate (On plate)
//   {"hover_face": n} light that face as if the mouse were on it, 0 to put it out
//   {"hover_point": [x, y, z]} light the selected part's surface nearest that point (printer mm), false to put it out
//   {"lay_point": [x, y, z]} On plate's click there: that surface turned to face the plate
//   {"move": [x, y]} (mm from the plate's centre) {"nudge": [dx, dy]} {"centre": true} {"turn": 90}
//   {"slide_on": true} {"drag": [handle, amount, snap]} one whole drag of a handle in the 3D view
//     (handle: "move_x" | "move_y" | "turn_x" | "turn_y" | "turn_z"; mm or degrees; snap as with ⇧)
//   {"undo": n} {"redo": n} {"shortcuts": true | false}
//   {"step": "model" | "orient" | "supports" | "layers" | "print"} (any place, any time) {"layer": n (1-based)} {"show_below": bool}
//   {"cube_hover": [x, y] | false} the view cube as if the pointer were at that point of it (pixels from its centre, y down)
//   {"cube_click": [x, y]} a click there: a face's middle, an edge or a corner {"cube_drag": [dx, dy]} the cube dragged
//   {"mirror": "x" | "y" | "z"} the selected part (left to right, front to back, top to bottom)
//   {"duplicate": n} n copies of the selected part {"arrange": gap_mm} every part laid out (gap optional)
//   {"arrange_turn": bool} whether Arrange may turn parts about the vertical (on unless set)
//   {"layouts": "find" | "close"} Arrange's picker {"layout_use": n} use its nth layout (1 = the first)
//   {"part_menu": n} part n's menu (double-click, right-click) open {"part_menu_duplicate": n} its Duplicate
//   {"split": true} the selected part into its shells {"merge_pick": [n, ...]} (1-based) only these are joined next
//   {"merge_parts": "join" | "fuse"} {"collisions": "wait" | gap_mm} wait for the check, or set its least gap
//   {"measure": [[x, y, z], [x, y, z]]} clicks, in mm on the plate, each put on the surface along the line to the
//     middle of the part whose middle is nearest it; {"measure": "clear"} starts again
//   {"tool": "on_plate" | "move" | "rotate" | "scale" | "mirror" | "duplicate" | "arrange" | "measure" | "supports" | "hollow" | "repair" |
//     "label" | "combine" | "cut" | "merge" | "split" | "none"} as the tool
//     buttons (again on the open one closes its panel) {"close_tool": true} {"job_tab": "checks" | "hollows" | "collisions"}
//   {"cut_plane": ["z" | "x" | "y", mm]} {"cut_keep": "both" | "above" | "below"} {"cut_apply": true} (then "wait": "jobs"): the Cut tool
//     (z: mm above where the part stands; x, y: mm from the plate's centre; above: top, right or back)
//   {"label_set": {"text": s, "height": mm, "depth": mm, "engrave": bool}} {"label_at": [x, y, z, dx, dy, dz]} (a click
//     on the part along that ray) {"label_apply": true}: the Label tool
//   {"combine_with": n (1-based part)} {"combine_mode": "join" | "subtract" | "overlap"} {"combine_apply": true}: the Combine tool, A = the selected part
//   {"side": "front" | "back" | "left" | "right" | "top" | "bottom"}
//   {"orient": "find" | "settings"} {"use": 1 | 2 | 3, or 0 to keep how it sits}
//   {"supports": "generate" | "now"} ("now": the accent button: shows Supports and makes them) {"tip_size": 0.3 | 0.4 | 0.6} {"spacing": 1 to 2} {"merge": bool}
//   {"quick": {"how_many": 1-5, "tip": 0.3 | 0.4 | 0.6, "look_further": bool}} (the quick support controls) {"raft": bool} {"raft_type": "pads" | "full"} {"lift": 1-10 mm} {"height_correction": 0-0.5 mm} (with no raft) {"quick_reset": true} {"scroll_panel": "end" | "start"} (the open tool's panel)
//   {"click_part": n} a click with the mouse on part n's middle (1-based) in the 3D view {"click_empty": true} on the
//     plate where no part is {"handles_shown": bool} fails unless the handles that place a part are (not) shown
//   {"lift_slide": [from, to]} the Lift height slider pressed at stop `from` with the mouse, dragged a stop at a
//     time to `to` and let go, a few frames at each stop {"lift_is": mm} fails the script unless the lift is that
//   {"supports_view": "supports" | "tips" | "why" | "risk"} {"select_tip": index} {"problems": bool}
//   {"risk": "wait" | "show"} lets the replay of the print finish, or shows the Risk view ("Show them on the model")
//   {"risk_place": n} picks the n-th place that may not print (1-based; 0: none) {"risk_layer": n} its "Go to layer"
//   {"layers_risk": bool} Layers' "Show risk" {"risk_colour": "lost" | "breaks"} what the Risk view and Layers'
//     "Show risk" paint: what may not print, or where it may break
//   {"advanced": "open" | "close" | "reset" | "apply"} {"setting": [key, value]} (keys: advancedSettings())
//   {"exposures": [normal_s, bottom_s]} {"sample": path | "@demo-sample"} (a 0.03 mm print file)
//   {"drive": name} adds a stand-in USB drive (an empty folder) and picks it; {"drive": "/abs/path"}
//     picks the drive mounted there, as the system lists it (a disk image, for a real FAT32 or exFAT)
//   {"save": true} as the Save .goo button (asks about orientation once; with no drive, a dialog;
//     on a drive that has a file of that name, "Replace … on …?")
//   {"save_to": path | "@demo"} saves straight to a path, no questions; {"saved": "back"}
//   {"answer": "save_anyway" | "cancel"} the orientation question
//   {"replace": true | false} "Replace … on …?": Replace, or Cancel
//   {"mock_printer": true | "silent"} a printer on loopback (or none answering); {"search": true}
//   {"save_target": "wifi" | "folder"}
//   {"printer": n (1-based)} {"start_print": bool} {"send": "go" | "close"}
//     (these printer steps, and save_target "wifi", fail in a copy built without Wi-Fi sending)
//   {"edit_tips": bool} {"tip_tool": "select" | "add" | "zone"} {"tip_select": i} {"tip_delete": i}
//   {"tip_resize": [i, mm]} {"tip_pin": i} {"tip_undo": i | -1 | "all"}
//   {"zone": {"across": mm, "through": bool, "supports_too": bool}} the Zone tool's controls (new zones take them)
//   {"zones_shown": bool} the Supports view's Zones toggle {"zone_pick": n} the nth edit (0-based) is the picked zone
//   {"tip_delete_over": mm} Delete on every tip higher than that above the plate, one after the other (waits for each)
//   {"tip_add_near" | "tip_zone_near" | "tip_move_near": [i, dx, dy]} (up from below the plate, near tip i)
//   {"orientation_piece": path | "@demo"} {"orientation_sample": path | "@stand-in-flip-y" (-flip-x, -as-is)}
//   {"orientation_fix": "use"} {"hinge": "back" | "left" | "right" | "front" | "none"}
//   {"frames": n} renders n frames (lets per-frame work, like background scoring, start)
//   {"screen": "home" | "job" | "calibrate" | "orientation_check" | "printer" | "about"} {"view": "front" | "side" | "angled" | "below" | "top"}
//   {"look_at": [x, y, z, radius] | [radius]} the view turned on that point (printer mm; or the one it is on), as near as frames that much round it
//   {"view_turn": [yaw, pitch]} the view turned by those degrees
// Shots are written as <dir>/<name>.png once two consecutive frames are
// identical.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace gui {

class App;

class Script {
public:
    explicit Script(const std::string& path);
    int width() const { return width_; }
    int height() const { return height_; }
    float scale() const { return scale_; }

    // `render` draws one whole frame offscreen and returns its RGBA pixels.
    // Returns the process exit code.
    int run(App& app, const std::string& shot_dir, const std::function<std::vector<uint8_t>()>& render);

    // The mouse, while a step moves it (screen points; the left button); none
    // otherwise, and the app gets no pointer.
    struct Pointer {
        float x = 0, y = 0;
        bool down = false;
    };
    const std::optional<Pointer>& pointer() const { return pointer_; }

private:
    nlohmann::json steps_;
    std::optional<Pointer> pointer_;
    int width_ = 1440, height_ = 900;
    float scale_ = 1;
};

}  // namespace gui
