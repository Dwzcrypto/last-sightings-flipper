# 👻 THE LAST SIGHTINGS — Flipper Zero Apps

Free Flipper Zero apps from **The Last Sightings**, a paranormal studio in Murfreesboro, Tennessee — games and field tools for investigators, night owls, and anyone who hears something in the walls at 3 AM.

Built for **official Flipper Zero firmware**. Every app here is free and open source (MIT) — grab the prebuilt `.fap`, or build from source with [uFBT](https://github.com/flipperdevices/flipperzero-ufbt).

## 📱 The apps

| App | What it does | Status | Download |
|---|---|---|---|
| **Trail Runner** | Endless graveyard runner — skeleton hound, UP jumps, DOWN ducks | ✅ tested on hardware | [⬇ Trail-Runner.fap](apps/trail-runner/dist/Trail-Runner.fap) |
| **Tron Trails** | Light-cycle duel vs the CPU, first to 3 rounds | ✅ tested on hardware | [⬇ Tron-Trails.fap](apps/tron-trails/dist/Tron-Trails.fap) |
| **Demon Maze** | Demonic Pac-Man — devour souls, dodge 4 exorcists, power-orb chain | ✅ tested on hardware | [⬇ Demon-Maze.fap](apps/demon-maze/dist/Demon-Maze.fap) |
| **Serpent Run** | Graveyard snake — eat souls, grow longer and faster | ✅ tested on hardware | [⬇ Serpent-Run.fap](apps/serpent-run/dist/Serpent-Run.fap) |
| **Spirit Lantern** | Investigation lantern — steady, candle flicker, strobe, SOS loop | 🧪 awaiting hardware test | [⬇ Spirit-Lantern.fap](apps/spirit-lantern/dist/Spirit-Lantern.fap) |
| **Tempo Keeper** | Metronome 40–208 BPM with full-screen beat flash | 🧪 awaiting hardware test | [⬇ Tempo-Keeper.fap](apps/tempo-keeper/dist/Tempo-Keeper.fap) |
| **The Oracle** | Paranormal Magic 8-Ball — 16 ghostly answers | 🧪 awaiting hardware test | [⬇ The-Oracle.fap](apps/the-oracle/dist/The-Oracle.fap) |
| **Investigation Counter** | Ghost-hunt tally — knocks, voices, shadows, cold spots | 🧪 awaiting hardware test | [⬇ Investigation-Counter.fap](apps/investigation-counter/dist/Investigation-Counter.fap) |
| **IR Scout** | Learn/decode/save IR remotes + universal TV remote (your own gear) | 🧪 awaiting hardware test | [⬇ IR-Scout.fap](apps/ir-scout/dist/IR-Scout.fap) |
| **Tag Reader** | Read NTAG/Ultralight NFC tags, write preset NDEF to blank tags | 🧪 awaiting hardware test | [⬇ Tag-Reader.fap](apps/tag-reader/dist/Tag-Reader.fap) |
| **Signal Scope** | Receive-only sub-GHz signal-strength scope with live graph (never transmits) | 🧪 awaiting hardware test | [⬇ Signal-Scope.fap](apps/signal-scope/dist/Signal-Scope.fap) |
| **Cam Hunter** | Defensive sweep for transmitting hidden cameras/bugs — receive only, can't see WiFi/wired cameras | 🧪 awaiting hardware test | [⬇ Cam-Hunter.fap](apps/cam-hunter/dist/Cam-Hunter.fap) |
| **Storm Watch** | Decodes 433 MHz weather sensors (Fine Offset/Nexus/LaCrosse), receive only | 🧪 awaiting hardware test | [⬇ Storm-Watch.fap](apps/storm-watch/dist/Storm-Watch.fap) |
| **Crypt Synth** | 2-octave speaker piano + 3 dark arpeggio loops | 🧪 awaiting hardware test | [⬇ Crypt-Synth.fap](apps/crypt-synth/dist/Crypt-Synth.fap) |
| **Tracker Sniff** | Honest field guide to BLE tracker detection + your Flipper's own link monitor | 🧪 awaiting hardware test | [⬇ Tracker-Sniff.fap](apps/tracker-sniff/dist/Tracker-Sniff.fap) |

> 🧪 = built and checked, still awaiting its first run on real hardware — reports welcome. ✅ = confirmed running on our Flipper ("Onikduls").

Coming soon: **SIGHTINGS OS**, our own zombie-dolphin firmware — watch this space. 🧟🐬

## ⚙️ Install

**From your phone (no computer):**

1. Download the `.fap` file for the app you want.
2. Open the **Flipper mobile app** and connect to your Flipper over Bluetooth. If you don't see a file manager, turn on **Experimental Options** in the app's settings first — that's what unlocks uploading your own files.
3. Open the file manager, go to **SD Card / apps /** (Games in `apps/Games/`, tools in `apps/Tools/`), and upload the `.fap`.
4. On the Flipper, open **Apps** and run it.

**From a computer:**

1. Download the `.fap` file for the app you want.
2. Plug your Flipper in and open **qFlipper** → File Manager (or Flipper Lab in your browser).
3. Copy the `.fap` into **SD Card / apps /**.
4. Unplug, open **Apps** on the Flipper, and run it.

Either way it's the same idea: the `.fap` lands in the SD card's `apps` folder. If the Flipper refuses a file, it's almost always a firmware/API mismatch — these builds target official firmware.

## 🛠️ Build from source

Each app lives in `apps/<name>/` with its `application.fam`. With uFBT installed:

```bash
cd apps/serpent-run
ufbt
```

The built `.fap` lands in `dist/`.

## 🔗 More from The Last Sightings

- 🌐 **Blog** — stories, games & field tools: https://thelastsightings.blogspot.com
- 🗝️ **Night Vault Club** — members-only spells, drops & early builds: https://ko-fi.com/thelastsightings
- ▶️ **YouTube** — @TheLastSightings
- 🛒 **Etsy shop** — game packs, books & tools: https://www.etsy.com/shop/Bigdwz
- 🌲 **Everything in one place**: https://linktr.ee/bigdwz

## ⚖️ The honest part

Entertainment and defensive/own-gear tools only. Radio apps here are **receive-only** — they listen, they never transmit. Nothing in this repo clones badges, cracks locks, or touches gear that isn't yours. RF hits are real radio signals from real devices nearby; whether any of them are ghosts is entirely your call. 👻

## 📜 License

MIT — see [LICENSE](LICENSE). Take them, remix them, haunt responsibly.

---

*Harm none. Check the mundane. Keep the light.* 🕯️
