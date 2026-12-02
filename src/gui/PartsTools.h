// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#pragma once
// The parts tools' logic: Duplicate, Arrange, Split and Merge. Each one reads
// the job and changes a working copy of its parts (PartsEdit), so the app can
// make it one undo step through App::editParts. No UI here.
//
// Every function says plainly in its report what it did and what it did not.

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Document.h"
#include "Parts.h"
#include "core/JobControl.h"

namespace gui {

inline constexpr int kMaxCopies = 24;  // Duplicate: the most copies in one go
inline constexpr int kMaxPieces = 50;  // Split: the most parts one part is split into

// What a parts tool did.
struct ToolReport {
    bool changed = false;  // the parts were changed
    int wanted = 0;        // how many it was asked to make or place
    int done = 0;          // how many it did
    std::string message;   // in words, for the panel
};

// Copies of the selected part, each turned as it is. Every part stays where
// it is: each copy goes in a clear spot on the plate (ops::copySpots, by each
// part's outline seen from above, wherever there is room: between parts,
// beside one, round its corners), near the part where it can, `gap` mm from
// every part, its raft clear of theirs and the plate's margin kept. A copy
// that has no room is not made, and the report says why: no clear spot left,
// the part would have to move, the plate is too small for two, or the part
// is bigger than the plate.
ToolReport duplicatePart(const Document& doc, PartsEdit& e, int copies, double gap);

// "3 parts"; "a, b and c": for the tools' reports.
std::string plural(int n, const char* one, const char* many);
std::string namesOf(const std::vector<std::string>& names);

// Every part laid out on the plate, `gap` mm apart (ops::arrange), the whole
// layout centred on the plate. A part that has no room stays where it is.
// With `turn`, when they don't all fit as they are, each part is turned about
// the vertical to where it takes the least room (ops::smallestTurn), and a
// quarter turn more where that fits better; only its turn about the vertical
// changes, so it stands as it did. Arranging again gives the same layout.
ToolReport arrangeParts(const Document& doc, PartsEdit& e, double gap, bool turn = true);

// How many shells a part has (what Split would make of it), counted once per
// mesh and kept.
int shellsOf(const Part& part);
// Splits a part into its shells, each its own part standing where it did.
ToolReport splitPart(const Document& doc, PartsEdit& e, int part_id);

// Joins the parts `ids` (at least two) into one. `fuse` false: the shells
// stay as they are, only the part is one. `fuse` true: where they overlap
// they become one solid (Manifold's union); needs closed meshes.
ToolReport mergeParts(const Document& doc, PartsEdit& e, const std::vector<int>& ids, bool fuse);

// Fuse in two halves, so the app can do the slow one in the background.
// fuseMeshes: Manifold's union of placed meshes (each with its part's name,
// for the message), checking `ctl` between parts; ok false with the reason
// in plain words when a mesh isn't closed or the union fails. mergeFused:
// the parts `ids` become one part holding `fused` (what fuseMeshes made).
struct FuseResult {
    bool ok = false;
    std::string message;
    fruit::TriangleMesh mesh;
};
FuseResult fuseMeshes(const std::vector<std::pair<std::string, fruit::TriangleMesh>>& meshes,
                      const fruit::JobControl& ctl);
ToolReport mergeFused(const Document& doc, PartsEdit& e, const std::vector<int>& ids, fruit::TriangleMesh fused);

// A name for a copy or a piece: `base` without a trailing " 2", then " 2",
// " 3"... until it is not in `taken`.
std::string numberedName(const std::string& base, const std::vector<std::string>& taken);

// The tools' settings, kept with the app while a job is open.
struct PartsToolState {
    int copies = 1;            // Duplicate
    double arrange_gap = 2.0;       // Arrange, mm: between the parts' rafts
    bool arrange_turn = true;       // Arrange may turn parts about the vertical
    std::vector<int> merge_off;     // Merge: parts left out (ids); all others are joined
    ToolReport last;           // the last thing a tool did
    int last_tool = 0;         // which tool made it (a Tool value)
    int last_revision = -1;    // the job's revision just after it: the report shows until it changes
    std::weak_ptr<const Document> last_doc;  // the job it was for (sameJob: revisions repeat across jobs)
    bool fusing = false;       // Merge's Fuse is working in the background
};

}  // namespace gui
