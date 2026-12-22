# Cam Hunter v1.0

A **defensive** hidden-camera / RF-bug scanner for Flipper Zero
(official firmware 1.5.1, API 88.2). For checking **your own spaces**
for transmitting wireless devices.

## Install

Copy `Cam-Hunter.fap` to the SD card at:

```
apps/Tools/Cam-Hunter.fap
```

Then open **Apps → Tools → Cam Hunter** on the Flipper.

## What it does

Analog wireless cameras and bugs that **transmit** on sub-GHz radio
leave a persistent RF carrier. Cam Hunter finds that carrier:

### SWEEP mode (menu: "Sweep - INT antenna" / "Sweep - EXT antenna")

Sweeps a curated list of ~90 frequencies — the classic analog
camera/bug spot channels (315, 418, 433.92, 868.35, 915 MHz) plus
stepped coverage of all three CC1101 ranges (300–348, 387–464,
779–928 MHz) — reading RSSI at each stop, about one full sweep
every ~3 seconds.

A frequency whose signal clears the threshold on **2 or more
consecutive sweeps** is flagged as a **SUSPECT** and listed with its
peak strength and streak count. Random noise blips don't repeat;
a real transmitter does.

### TRACK mode (menu: "Track a signal", or OK while sweeping)

Pick a suspect (or a preset frequency) and you get a proximity
meter: big live dBm readout, peak hold, and a signal bar updating
~30×/second. Play hot/cold — walk around and the number climbs as
you get closer to the source.

### Controls

| Screen | Keys |
|---|---|
| Sweep | **Up/Down** threshold ±2 dBm (default −70) · **Left/Right** switch INT/EXT antenna · **OK** track the strongest suspect · **Back** menu |
| Track | **Up/Down** fine-tune ±0.1 MHz · **Left/Right** ±1 MHz · **OK** switch INT/EXT antenna · **Back** back to where you came from |
| About | **Any key** flips page · **Back** menu |

Menu also has **Reset sweep data** (clears suspects/streaks).

**EXT** is the external CC1101 board on the GPIO header (the Kasiin
module) — it hears better than the internal antenna. If the board
isn't connected, the screen says "EXT board not found" instead of
crashing.

## It never transmits

Receive only. The symbol check on the shipped binary confirms the
only sub-GHz calls are the receive-side ones (`set_rx`, `flush_rx`,
`get_rssi`) — there is **no TX import at all**.

## Honest limits (also on the in-app About screen)

> Finds cameras/bugs that TRANSMIT on sub-GHz radio. Cannot see
> WiFi cameras (2.4/5 GHz), wired cameras, or cameras that only
> record to a card. For those, check lenses with a light.

Frequencies above 928 MHz (like 1.2 GHz analog video) are outside
what the CC1101 chip can hear at all — no Flipper app can sweep
them. RSSI is the CC1101's raw meter reading: great for "something
is transmitting near here, and it's *that* way," not a calibrated
lab value. A strong suspect can also be an innocent transmitter
(remote sensors, weather stations, tire-pressure senders live on
these bands too) — Cam Hunter finds *transmitters*; deciding which
one is a camera is still your job.

## Build notes

- Architecture is the Band Scanner Test probe's / Signal Scope's
  surviving pattern: stock Submenus for picking, custom views with
  draw/enter/previous callbacks only, keys via the input-events
  pubsub → custom events, radio bring-up in the probe's exact
  S1–S6 order with on-screen `FAIL S<n>` reporting.
- **No `view_set_input_callback`** in the binary (verified by symbol
  check — 0 in undefined imports, 0 in the full symbol table;
  58 undefined imports total).
- APPCHK: PASS (Target 7, API 88.2).
- **Not yet proven on Onikduls.** It builds clean and passes every
  check we have, but Donald's load test on the real Flipper is the
  only proof.
