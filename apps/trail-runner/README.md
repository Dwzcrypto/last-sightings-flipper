# Trail Runner — Flipper Zero game

Endless graveyard trail runner for official firmware 1.5.1 (Target 7, API 88.2).

A skeleton hound auto-runs a haunted trail under the moon. Gravestones and
fallen logs block the ground; hanging branches and bats block the air.

## Controls

- **OK** — start / run again (death screen)
- **UP** — jump (gravestones, logs). Press DOWN mid-jump to fast-fall.
- **DOWN** — duck (branches, bats). Hold to stay down; a tap ducks ~350 ms minimum.
- **Back** — exit the app, from any screen.

Speed climbs with distance. Score = distance + 5-point near-miss bonuses
for clean leaps over ground obstacles and clean ducks under air obstacles.
Best score is kept in RAM for the session (v1 — it resets when the app closes).

## Architecture note

Built on the probe pattern from `~/workspace/proactivity/flipper-forensics/FINDINGS.md`:
one View with draw/enter/previous callbacks only. **No `view_set_input_callback`
anywhere** (verified absent from the binary with nm). Keys arrive through the
input-events pubsub (`RECORD_INPUT_EVENTS` + `furi_pubsub_subscribe`) and are
translated into view-dispatcher custom events; the game loop is a FuriTimer
posting custom events, exactly like the Band Scanner Test probe. GUI record
only — no storage, no other records opened.

## Build

`~/workspace/flipper-ghost-scanner/.venv/bin/ufbt` in this directory.
APPCHK: PASS (Target 7, API 88.2). Size 7,760 B, MD5 `7df6a745c71c74cc8d4bccc5f0911144`.
