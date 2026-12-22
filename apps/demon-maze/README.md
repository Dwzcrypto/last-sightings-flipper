# Demon Maze — Flipper Zero

A demonic Pac-Man-style maze game for Flipper Zero (official firmware 1.5.1).

You are a little demon turned loose in a maze of **souls**. Eat every soul
to clear the level — but four cultist **exorcists** are hunting you. Grab a
**power orb** (the big pulsing dots in the corners) and for about six seconds
the hunt flips: the exorcists turn pale and *you* eat *them* —
200 / 400 / 800 / 1600 points for a chain. You have 3 lives, and every level
the exorcists get faster.

## Controls

- **Title screen:** OK = start
- **D-pad:** steer the demon (queue your turn early — he turns the moment
  the corridor opens, just like classic Pac-Man)
- **OK while playing:** pause / resume
- **Game over screen:** OK = retry
- **Back:** exits cleanly from anywhere

## The four exorcists

Each one hunts differently:

- **The Chaser** — comes straight at you.
- **The Ambusher** — aims for the tile *ahead* of where you're heading.
- **The Stalker** — hunts from far away, lurks near his corner when close.
- **The Trickster** — alternates between hunting you and haunting his corner.

Every ~20 seconds they briefly scatter back toward their corners — that's
your breather. Hollow-outline exorcists are still "gathering courage" and
can't hurt you yet; they fill in solid when they join the hunt.

## Scoring

- Soul: 10
- Power orb: 50
- Exorcist chain during one power orb: 200 / 400 / 800 / 1600

High score is kept in memory for the session (v1 — it resets when the app
closes).

## Install

Copy `Demon-Maze.fap` to the Flipper's SD card under `apps/Games/`
(qFlipper: SD Card → apps → Games), then on the Flipper:
**Apps → Games → Demon Maze**.

## Build notes

Built with ufbt against the official 1.5.1 SDK (Target 7, API 88.2),
APPCHK passed. Architecture follows the probe-proven pattern from
`~/workspace/proactivity/flipper-forensics/FINDINGS.md`: the app never calls
`view_set_input_callback` (verified absent from the binary with nm);
D-pad input arrives via the input service pubsub (`RECORD_INPUT_EVENTS`)
and is handed to the view dispatcher as custom events, and the game loop
is a FuriTimer → custom event, same as the step-probe that runs on
Donald's unit.
