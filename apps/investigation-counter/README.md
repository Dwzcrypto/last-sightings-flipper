# Investigation Counter — Flipper Zero tally tool

A four-channel tally counter for ghost hunts.

**Install:** copy `Investigation-Counter.fap` to the Flipper SD card at
`apps/Tools/`, then open Apps → Tools → Investigation Counter.

**Controls:**
- Categories: **KNOCKS · VOICES · SHADOWS · COLD SPOTS**
- **Left / Right** — switch category
- **Up** — +1 · **Down** — −1 (never below 0)
- **OK** — resets ONLY the current category to 0
- The current count shows big in the middle; a totals line along the
  bottom shows all four counts plus the grand total
- Counts live in RAM for the session only — closing the app clears them
- **Back** — exits from anywhere

**Build notes:** official firmware 1.5.1 SDK (Target 7, API 88.2), APPCHK
PASS. Input comes only through the input-events pubsub → custom events;
the single View registers draw/enter/previous callbacks only — no
`view_set_input_callback` anywhere in the binary (nm-verified). Purely
event-driven, no storage writes.

**Status: NOT hardware-proven. Donald's load test on Onikduls is the only proof.**
