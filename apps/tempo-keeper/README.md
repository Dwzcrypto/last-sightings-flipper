# Tempo Keeper — Flipper Zero metronome

A musician's metronome for Donald's song work.

**Install:** copy `Tempo-Keeper.fap` to the Flipper SD card at `apps/Tools/`,
then open Apps → Tools → Tempo Keeper.

**Controls:**
- Title screen shows **TEMPO KEEPER v1.0** — press **OK** to start the beat
- **Up / Down** — BPM ±1 (hold to keep stepping)
- **Left / Right** — BPM ±10
- Range: **40–208 BPM** (starts at 120)
- The screen flashes on every beat; every 4th beat (the downbeat) flashes
  the whole screen, and four beat dots under the BPM track the bar
- **OK** — stop / start again
- **Back** — exits from anywhere

**Build notes:** official firmware 1.5.1 SDK (Target 7, API 88.2), APPCHK
PASS. Input comes only through the input-events pubsub → custom events;
the single View registers draw/enter/previous callbacks only — no
`view_set_input_callback` anywhere in the binary (nm-verified). Beat loop
is a FuriTimer → custom event. No storage writes.

**Status: NOT hardware-proven. Donald's load test on Onikduls is the only proof.**
