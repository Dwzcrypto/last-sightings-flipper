# Crypt Synth v1.0

A dark little chiptune toy for the Flipper Zero speaker
(official firmware 1.5.1, API 88.2).

## Install

Copy `Crypt-Synth.fap` to the SD card at:

```
apps/Tools/Crypt-Synth.fap
```

Then open **Apps → Tools → Crypt Synth** on the Flipper.

## Modes

Pick from the menu:

- **Play keyboard** — a 2-octave piano strip (24 semitone
  cells; black keys drawn short, the selected note filled).
  - **Left / Right** — move one semitone (glides if held down
    while a note is playing)
  - **Up / Down** — shift one octave (range C2–B5)
  - **Hold OK** — play the note; release stops it
  - The note name, octave and frequency in Hz are shown.
- **Loop: Graveyard Arp** — A-minor arpeggio, 16 steps @ 150 ms
- **Loop: Crypt Bass** — D-minor bass pulse, 16 steps @ 170 ms
- **Loop: Hollow Bells** — E-minor sparse bells, 16 steps @ 220 ms
  - **OK** — start/stop the loop; the step LEDs chase the beat.

**Back** returns to the menu (and always stops the sound and
releases the speaker).

## Notes on the speaker

Sound uses the exported speaker API — verified present in the
API 88.2 symbol table before building (`furi_hal_speaker_acquire`,
`_start`, `_set_volume`, `_stop`, `_release`). The synth acquires
the speaker when its screen opens and releases it when you back
out. If another app/service owns the speaker at that moment, the
screen shows **SPEAKER BUSY** rather than stealing it. Volume is
fixed at 0.6 — loud enough to enjoy, capped to stay sane.

## Architecture notes

Stock Submenu for mode pick; single view with draw/enter/previous
callbacks only; keys via the input pubsub (OK Press **and**
Release are forwarded, which is what makes hold-to-play work);
the loop player runs on a FuriTimer through custom events.
**No `view_set_input_callback`** anywhere (verified absent from
the built `.fap` with nm).

## Status

Built clean, APPCHK pass (Target 7, API 88.2). **Not yet run on
hardware** — Donald's load test on Onikduls is the only proof.
