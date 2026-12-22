# Serpent Run — Flipper Zero game

Classic snake, Last Sightings flavor, for official firmware 1.5.1
(Target 7, API 88.2). A serpent slithers a walled graveyard eating
souls. Every soul makes it longer — and faster (150 ms/step down to
75 ms/step). The tombstone border kills, and so does biting your own
tail (the tail cell itself is safe as it moves away, classic rules).

## Controls

- **OK** — start (after the 3-second countdown) / run again on the game-over screen.
- **D-pad** — steer. Turns can be queued during the countdown; a
  180° reversal is ignored, so you can't suicide by double-tapping.
- **Back** — exit the app, from any screen.

Score: 10 points per soul. High score is kept in RAM for the session
(it resets when the app closes).

## Install

Copy `Serpent-Run.fap` to the SD card at `apps/Games/`, then open
Apps → Games → Serpent Run.

## Architecture note

Built on the probe pattern from `~/workspace/proactivity/flipper-forensics/FINDINGS.md`:
one View with draw/enter/previous callbacks only. The raw view input
callback is **not used anywhere** (verified absent from the binary's
undefined imports with nm). Keys arrive through the input-events pubsub
(`RECORD_INPUT_EVENTS` + `furi_pubsub_subscribe`) and are translated
into view-dispatcher custom events; the game loop is a FuriTimer
posting custom events. GUI + input-events records only, 4 KB stack,
no storage.

## Build

`~/workspace/flipper-ghost-scanner/.venv/bin/ufbt` in this directory.
APPCHK: PASS (Target 7, API 88.2). Size 6,800 B, MD5 `5d2402b138799250151b6f232deeb562`.
Undefined imports: 41; forbidden input-callback symbol: 0 matches.

**Not hardware-proven.** Only Donald's load test on Onikduls counts as proof.
