# Polarity Checker – Enclosure Design Notes

Status (11 Dec 2026): first test print done in Bambu PA6-CF (fit test only). Front shell v2 changes below. Prototype printed on the company Bambu X1 Carbon; PETG for the operators' units (PA6-CF may be slightly conductive over the XT60 pins).

## Coordinates
KiCad STEP export, board-centre origin. X = board length (XT60 end at −X), Z = 0 on the display side of the board, components toward +Z. The display side (front of the product) faces −Z, so the model shows the device upside down. Reading orientation for the operator: XT60 at the bottom, flex-slot end at the top.

## Key geometry (from STEP and datasheet)
- PCB 60 × 40 × 1.6 mm (STEP shows 1.51 = core only). Holes ⌀2.2 at ±26, ±16.
- Display ER-TFT0.90-1: round, glass ⌀24.84, active area ⌀23.04, 2.0 mm thick. Moved +1 mm toward the slot: centre X 5.2, Y 0. Ledge (flex bond) on slot side to X 19.61, 12.9 mm wide, treated as display height.
- Flex slot in PCB: X 27–28, Y ±4.3. Flex 9.7 mm wide.
- XT60PW-M (male, shrouded): face flush with board edge (X −29.95), D-profile 15.5 × 8.1 mm, body Z 1.9–10.0, rear face X −11.75. Pins protrude ~2.0 mm on the display side (X −20.35 to −12.35, Y ±7).

## Decisions
- Front: one flat face, 3.2 mm thick, resting on the board. No raised step. Vertical corners r3 (made in the base sketch).
- Display behind a lip: window ⌀23.84 (0.5 mm overlap on the glass edge; 1 mm eats pixels), 0.6 mm chamfer as a bezel.
- Inside the front face: display recess 2.1 mm deep (round glass + ledge + tail), flex channel 2.1 mm deep to X 28.5, pin pocket 2.4 mm deep (0.8 mm plastic over pins).
- Front face perimeter on the display side: chamfer, not fillet (that face prints on the bed).
- Logo: "Max Joule" in the Fandore font (Gelasmantra), engraved 0.3 mm into the display face, 34 mm long × ~2.4 mm tall (thinnest printable strokes), centred at X 22.0 / Y 0: above the display in reading orientation, between the bezel and the top countersinks (0.9 mm clear of them). Not below the display: the XT60 pin pocket there leaves only 0.8 mm of plastic over pack voltage. Made by Add_Logo_Engraving.FCMacro (Logo_Sketch + Logo pocket in Front). Leaves 0.8 mm over the flex channel. Check the font licence allows commercial use.
- Back shell: block 13 mm tall from Z 0, board slot 1.6 mm deep running out to X −30, cavity 11 mm high stopping at X −28. 2 mm walls and roof.
- XT60 end: case end flush with the board edge; the end wall sits on the last 2 mm of the board; rectangular opening around the XT60 with 0.4 mm clearance (Y ±8.15, Z 1.5–10.4). No recess. Board edge visible under the XT60 between the shells.
- No push rib behind the XT60: it is firmly soldered and stronger than the case.
- Closing: 4 × M2 × 12 countersunk self-tapping screws from the display side, through the PCB holes, into posts in the back shell. Countersink ⌀4.2, clearance hole ⌀2.4. Posts ⌀5 (⌀7 rejected: too close to solder pads on the real board), pilot hole ⌀1.7, posts 9.4 mm long from the roof down to the board surface. A stepped post (⌀5 at the bottom, wider above) is the fallback if posts prove weak.
- J3 (debug header): no opening. All boards are flashed and calibrated before the case is closed.
- Case outside: 62.3 × 44.6 mm, corners r3, total thickness ≈16.2 mm.
- All dimensions live in the Params spreadsheet (macro Create_Params_v2.FCMacro, then manual additions: window_overlap, window_d, slot_x1, flex_hw, flex_clear, clear_d, csk_d, back_top, cavity_H, pilot_d).

## Test print 1 results (11 Dec 2026) → v2 changes (all via Params)
- Flex channel too narrow: flex_clear 0.35 → 0.85 mm (channel 10.4 → 11.4 mm wide).
- Display recess too short on the slot side (display-to-flex shoulder): disp_base_x1 19.72 → 20.72 mm (recess 27.45 → 28.45 mm). The flex channel start follows automatically.
- XT60 pin pocket too tight: pin_margin 0.5 → 1.0 mm (pocket 9 × 15 → 10 × 16 mm, one pocket for all 4 pins). Depth unchanged (deeper would leave < 0.8 mm plastic over the pins).
- Print notes: PA6-CF on textured PEI with Bambu liquid glue worked; lidar flow calibration fails on the textured plate (ignore it). 0.20 mm Standard, 3 walls, 15 % infill, 5 mm brim, no supports: ~48 min, 16 g.

## FreeCAD lessons (for the next session)
- Draw a shape roughly where it will end up before adding constraints, otherwise a locked corner jumps past the opposite edge and the shape flips.
- Round rectangle corners in the sketch (Sketcher Tools → Fillet on the corner points), after the rectangle is constrained.
- Pad/Pocket act on the selected item: select only the sketch first.
- Navigation style set to Gesture.
- Exporting: select the body → File → Export → STEP. In Bambu Studio, split to objects, arrange (A), lay on face (F).

## Next
- Run the logo macro, re-export Front.step and reprint the front shell (v2).
- Check back shell fit, XT60 mating with a real pack plug, display behind the window, screw bite.
