# Signal Scope v1.0

Receive-only Sub-GHz RSSI analyzer for Flipper Zero
(official firmware 1.5.1, API 88.2).

## Install

Copy `Signal-Scope.fap` to the SD card at:

```
apps/Tools/Signal-Scope.fap
```

Then open **Apps → Tools → Signal Scope** on the Flipper.

## What it does

Pick a band + antenna from the menu:

- **315 MHz, 433.92 MHz, 868 MHz (868.35), 915 MHz**
- **INT** — the Flipper's internal CC1101
- **EXT** — an external CC1101 board on the GPIO header
  (e.g. the Kasiin module)

The scope screen shows the **live RSSI in dBm** (big numbers), a
**peak-hold** value, and a scrolling **bar graph** of the last ~10
seconds of signal strength (-110 dBm at the bottom, -35 dBm at the
top). Updates 10×/second. Back returns to the band menu.

If the EXT board isn't connected, the screen says so
("EXT board not found") instead of crashing.

## It never transmits

This is a listening tool only. There is **no TX code path in the
binary at all** — the symbol check confirms the only "send" import
is the GUI's own custom-event call. It loads the same OOK 650 kHz
async preset the stock scanner uses and just meters the noise floor
and nearby signals.

## Honest notes

- The radio bring-up is the Band Scanner Test probe's exact S1–S6
  sequence (init → get device → begin-if-it-has-one → preset →
  frequency → RX), including its step-paint pauses; if a step fails
  the screen shows `FAIL S<n>` so we can see exactly where.
- Architecture follows the crash forensics: band picking is a stock
  Submenu, the scope view registers draw/enter/previous callbacks
  only, and there is **no `view_set_input_callback`** in the binary
  (verified by symbol check).
- RSSI is the CC1101's raw meter reading — great for "is something
  transmitting nearby and how strong," not a calibrated lab value.
- **Not yet proven on Onikduls.** It builds clean and passes APPCHK,
  but Donald's load test on the real Flipper is the only proof.
