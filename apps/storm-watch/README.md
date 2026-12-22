# Storm Watch v1.0

433.92 MHz home weather-station listener for Flipper Zero
(official firmware 1.5.1, API 88.2). **Receive only — it never transmits.**

## Install

Copy `Storm-Watch.fap` to the SD card at:

```
apps/Tools/Storm-Watch.fap
```

Then open **Apps → Tools → Storm Watch** on the Flipper.

## What it does

Pick an antenna (INT = internal CC1101, EXT = external board on
GPIO, e.g. the Kasiin module) and Storm Watch listens on
433.92 MHz. Decoded sensors appear most-recent-first with ID,
channel, temperature, humidity, battery flag and seconds since
last heard:

- **WH2 / WH2A / WH5** — Fine Offset temp/humidity sensors
  (WH2 also sold as Ambient Weather WH2-style and many no-name
  433 MHz sensors; WH2A form covers TFA 30.3225 temperature-only
  senders, shown as `TFA3225`)
- **NEXUS** — Nexus-TH and clones (FreeTec NC-7345, Solight
  TE82S, TFA 30.3209), channels 1–3
- **LACROS** — LaCrosse TX family (TX3/TX6/TX7 temperature and
  humidity senders, TX5U rain gauge tip counter)

Controls on the listening screen:

- **OK** — switch between the sensor list and the burst monitor
- **Left / Right** — switch INT ⇄ EXT antenna (radio re-starts)
- **Up / Down** — scroll
- **Back** — antenna menu, then exit

The **burst monitor** logs every RF burst it hears — duration,
pulse count, RSSI, age — including bursts from sensors it cannot
decode. If the yard is full of weather gear Storm Watch doesn't
know, you'll still see it talking here.

## Why it has its own decoders (API honesty)

The API 88.2 sub-GHz protocol registry was checked first
(`lib/subghz/protocols/protocol_items.c`): it contains 57
protocols — gate remotes, key fobs and similar — and **not one
weather-station protocol**. The exported `SubGhzReceiver`
therefore cannot decode any weather sensor, so Storm Watch feeds
the stock async-RX + `SubGhzWorker` pair stream into its own
decoders, written from the published rtl_433 protocol specs:

- Fine Offset: PWM (544 µs = 0, 1524 µs = 1, ~1036 µs gap),
  48/55/47-bit frames, **CRC-8 (poly 0x31) checked on every
  frame**, plus the WH2A sum byte.
- Nexus-TH: PPM (1 ms gap = 0, 2 ms gap = 1, ~4 ms sync),
  36-bit frames. This protocol has **no checksum** — validation
  is the constant `0xF` nibble, channel range, and humidity
  sanity, exactly the checks rtl_433 applies (minus its
  Rubicson-CRC cross-check, so a Rubicson/Solight-TE44 sender
  may occasionally show up labeled NEXUS).
- LaCrosse TX: PWM (550 µs = 1, 1400 µs = 0), 44-bit frames,
  **nibble checksum + value parity + repeated-value check**,
  all verified before a reading is shown.

## What it does NOT decode — on purpose

- **Oregon Scientific** (THGR122N, THGR810, WGR800, …): its
  Manchester stream needs precise half-bit alignment that we
  could not bench-verify without a sensor in hand. An unverified
  decoder would be a fake decode, so it isn't shipped. Oregon
  sensors still appear in the burst monitor.
- **Fine Offset WH24 / WH65 / WS69 all-in-one stations**
  (most Ambient Weather stations): these are **FSK**, not OOK —
  a different radio preset family than the OOK path this app
  (and the whole probe-proven family) is built on.
- 868/915 MHz variants of any of the above: Storm Watch is
  fixed to 433.92 MHz by design.

## Architecture notes

Same pattern as Signal Scope / Cam Hunter, from the probe that
survived Onikduls: probe S1–S6 radio bring-up, stock Submenu for
the antenna pick, a single view with draw/enter/previous
callbacks only, keys via the input pubsub, FuriTimer-driven
updates, stock teardown order. There is **no
`view_set_input_callback`** in this app (verified absent from the
built `.fap` with nm) and no transmit call of any kind.

## Status

Built clean, APPCHK pass (Target 7, API 88.2). **Not yet run on
hardware** — Donald's load test on Onikduls is the only proof.
