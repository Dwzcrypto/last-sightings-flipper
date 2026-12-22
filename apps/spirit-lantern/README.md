# Spirit Lantern — Flipper Zero tool

A full-screen investigation lantern for paranormal work, for official
firmware 1.5.1 (Target 7, API 88.2). The title screen shows
**SPIRIT LANTERN v1.0**; press OK and the screen becomes the light.

## Modes

- **STEADY** — constant full-white light.
- **CANDLE** — warm random flicker (eased, with occasional deep dips).
- **STROBE** — adjustable flash rate, 1–12 Hz.
- **SOS** — automatic Morse loop (··· −−− ···) that repeats forever.

On a 1-bit screen, "brightness" below 100% is rendered as a thinning
speckle over the white field.

## Controls

- **OK** — from the title screen, light the lantern; in Strobe/SOS, pause/resume.
- **Left / Right** — cycle modes (Steady → Candle → Strobe → SOS).
- **Up / Down** — adjust the current mode: brightness (Steady/Candle),
  flash rate (Strobe), SOS speed (Up = faster, Down = slower).
- **Back** — exit the app, from any screen.

## Install

Copy `Spirit-Lantern.fap` to the SD card at `apps/Tools/`, then open
Apps → Tools → Spirit Lantern.

## Architecture note

Built on the probe pattern from `~/workspace/proactivity/flipper-forensics/FINDINGS.md`:
one View with draw/enter/previous callbacks only. The raw view input
callback is **not used anywhere** (verified absent from the binary's
undefined imports with nm). Keys arrive through the input-events pubsub
(`RECORD_INPUT_EVENTS` + `furi_pubsub_subscribe`) and are translated
into view-dispatcher custom events; the loop is a FuriTimer posting
custom events. GUI + input-events records only, 4 KB stack, no storage.

## Build

`~/workspace/flipper-ghost-scanner/.venv/bin/ufbt` in this directory.
APPCHK: PASS (Target 7, API 88.2). Size 6,088 B, MD5 `ad2e584e57c1fe1e66b23f4c9cfc24d1`.
Undefined imports: 43; forbidden input-callback symbol: 0 matches.

**Not hardware-proven.** Only Donald's load test on Onikduls counts as proof.
