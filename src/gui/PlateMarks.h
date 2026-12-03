// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#pragma once
// The plate's own marks in the 3D view: which edge is the front (−Y, where you
// stand at the printer, as the view cube has it), and the side the vat hinges
// on, when the Printer page has it. They lie flat on the plate's plane just
// outside its edges, so no part ever stands on them, and their words read the
// right way round from the front.

#include <optional>
#include <vector>

#include "ops/TextSolid.h"
#include "printer/PrinterProfile.h"
#include "support/SupportSettings.h"
#include "view3d/Renderer.h"

namespace gui {

// Their size and room, in mm.
inline constexpr double kPlateMarkLetters = 7.0;  // height of a capital letter
inline constexpr double kPlateMarkGap = 4.0;      // from the edge (or the hinge bar, or the word before) to a word
inline constexpr double kHingeBarGap = 1.0;       // from the edge to the hinge bar
inline constexpr double kHingeBarWidth = 2.5;
inline constexpr double kHingeBarInset = 8.0;     // the bar stops short of the plate's corners by this

inline constexpr unsigned kFrontMarkRgb = 0x7A8291;
inline constexpr unsigned kHingeMarkRgb = 0xFF8F3F;  // the accent, as the Printer page draws the hinge

// "Front" beyond the front edge; with a hinge side, a bar along that edge and
// "Hinge" beyond it (between the bar and "Front", when the hinge is at the
// front). Each word comes twice: for a camera above the plate, and turned
// over for one below it, so it still reads from the front. `font`: empty for
// the Label tool's Inter Regular.
std::vector<Renderer::PlateMark> plateMarks(const fruit::PrinterProfile& printer,
                                            std::optional<fruit::HingeSide> hinge,
                                            const fruit::ops::FontData& font = {});

}  // namespace gui
