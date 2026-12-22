# IR Scout v1.0

IR signal scanner, signal library, and universal TV remote for Flipper Zero
(official firmware 1.5.1, API 88.2).

## Install

Copy `IR-Scout.fap` to the SD card at:

```
apps/Tools/IR-Scout.fap
```

Then open **Apps → Tools → IR Scout** on the Flipper.

## What it does

### Learn Signal
Point any remote at the Flipper's IR window and press a button.

- If the signal decodes, the screen shows **Protocol** (NEC, Samsung32,
  Sony SIRC, RC5, RC6, and every other protocol the stock decoder knows),
  **Address**, and **Command**.
- If it doesn't decode, the signal is kept as **RAW** and the screen shows
  its timing count.
- **Save** → name it with the on-screen keyboard. Signals are stored in
  stock FlipperFormat `.ir` format at `SD Card/infrared/ir_scout/`, so the
  stock Infrared app can open them too.
- **Retry** → listen again.

### Saved Signals
Lists everything in `infrared/ir_scout/`. Pick one → **Send Signal**
(parsed signals go out via `infrared_send`, RAW ones via
`infrared_send_raw_ext`, each with the protocol's standard repeat count)
or **Delete** (with confirmation).

### Universal TV
Pick a brand — **Samsung, LG, Sony, Vizio, TCL / Roku TV** — then tap
**Power, Vol +, Vol -, Mute,** or **Input** to send it.

The code table uses the widely published remote codes in the same
address/command values the stock `.ir` files carry; the Samsung, LG,
Sony, and Vizio entries match Donald's own house-remote file. TV
firmware varies by model and year: if a set doesn't respond to the
table, **Learn mode captures your exact remote in seconds** — that's
the guaranteed path.

## Controls

Everything is menus and stock screens: D-pad to move, OK to select,
Back to go back. The Learn screen itself takes no keys — when a signal
lands, a stock dialog offers **Save** / **Retry**.

## Honest notes

- Built on the post-forensics pattern (same architecture as IR Vault
  v1.1): stock GUI modules handle all keys, the one custom view is
  draw-only, and there is **no `view_set_input_callback`** in the binary
  (verified by symbol check — see the build report in the delivery
  message).
- The `infrared_signal_*` helper library isn't exported to external
  apps on 1.5.1, so file read/write uses raw FlipperFormat calls and
  TX uses `infrared_send` / `infrared_send_raw_ext` directly.
- **Not yet proven on Onikduls.** It builds clean and passes APPCHK,
  but Donald's load test on the real Flipper is the only proof — same
  as every app since the crash investigation.
