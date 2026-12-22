# Tracker Sniff v1.0

An **honest** BLE tracker detector for Flipper Zero
(official firmware 1.5.1, API 88.2).

## Install

Copy `Tracker-Sniff.fap` to the SD card at:

```
apps/Tools/Tracker-Sniff.fap
```

Then open **Apps → Tools → Tracker Sniff** on the Flipper.

## The hard truth this app is built on

**On official firmware 1.5.1, apps cannot scan Bluetooth
advertisements.** This was verified against the SDK symbol table
(API 88.2) before the app was written:

- The exported BLE API is **peripheral-only**: GATT profiles and
  the serial/HID services used by the Flipper phone app.
- There is **no GAP observer role**, no scan start/stop function,
  and **no HCI access** exported to external apps.
- The system BT service owns the BLE radio and does not share
  received advertisements with apps.

So the originally-wanted app — "scan the room, list nearby
AirTags/Tiles with RSSI, hunt one down with a proximity meter" —
**cannot be built for real on this firmware.** Any app on stock
1.5.1 that shows you a list of nearby trackers is making the
list up. Tracker Sniff refuses to fake it.

## What it actually does

Three pages (**Left / Right** to switch, **Up / Down** to scroll):

1. **STATUS** — the only live BLE data an app is allowed to
   read, labeled for exactly what it is: whether the Flipper's
   BLE stack and its link to the phone app are up, and the live
   RSSI of **that link** (`furi_hal_bt_get_rssi`). Useful for
   checking your own phone connection — it is *not* a tracker
   scan and the screen says so.
2. **WHY** — the API wall above, in plain words.
3. **GUIDE** — how tracker detection really works today:
   a separated AirTag plays a sound after 8–24 h (motion wakes
   it sooner); iPhones alert automatically; Android has
   unknown-tracker alerts (Android 14+) and Apple's free
   Tracker Detect app; where to check (bag linings, wheel
   wells); and how to silence one (AirTag: push-twist the steel
   back, remove the CR2032) or hand it to police.

## What would have to change

A real BLE advertisement scanner on Flipper needs a firmware
whose API exports a GAP observer/central role to apps. That is
a firmware-level feature, not something an external `.fap` can
add on official 1.5.1. If SIGHTINGS OS ever grows such an export,
this app's scan/list/proximity pages can be built for real —
until then, the honest subset is what ships.

## Architecture notes

Single view, draw/enter/previous callbacks only, keys via the
input pubsub, 500 ms FuriTimer refresh through custom events.
**No `view_set_input_callback`** (verified absent from the built
`.fap` with nm). No BLE connections are made, nothing is
transmitted by this app beyond what the firmware itself does,
and nothing is spoofed.

## Status

Built clean, APPCHK pass (Target 7, API 88.2). **Not yet run on
hardware** — Donald's load test on Onikduls is the only proof.
