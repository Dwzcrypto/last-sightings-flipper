# Tag Reader v1.0

NFC reader/writer for standard tags, for Flipper Zero
(official firmware 1.5.1, API 88.2).

## Install

Copy `Tag-Reader.fap` to the SD card at:

```
apps/Tools/Tag-Reader.fap
```

Then open **Apps → Tools → Tag Reader** on the Flipper.

## Read Tag

Hold a tag to the **back** of the Flipper.

- Detects NFC-A tags: **NTAG21x, MIFARE Ultralight, generic ISO14443-A**.
- Shows **Type, UID, ATQA, SAK**.
- On Type 2 tags (NTAG/Ultralight) it reads the user memory and
  displays the first **NDEF Text** or **URL** record it finds.
- Every successful read saves a `tag_<UID>.txt` info file to
  `SD Card/nfc/tag_reader/` (type, UID, ATQA, SAK, page counts,
  NDEF records).

## Write Tag

1. Pick a preset:
   - **Blog URL** — an NDEF link record for `https://thelastsightings.blogspot.com`
   - **Text: The Last Sightings** — an NDEF text record
   - **Custom text...** — type a short text on the on-screen keyboard
2. Hold a **blank or formatted NTAG/Ultralight tag** to the back and
   keep it still. The app first reads the tag to learn its exact
   type, then writes the NDEF message using the stock MF Ultralight
   poller write mode — the same machinery the stock NFC app uses.
3. "DONE!" means the record is on the tag. A phone held to the tag
   should now open the link / show the text.

Notes on writing: the tag's Capability Container is only written if
the tag doesn't already carry a valid one; the rest of the user area
is zeroed after the record so no stale bytes survive. Password-locked
tags report "Tag is password-locked" instead of failing silently.

## What it cannot do (API limits, stated plainly)

The 1.5.1 external-app NFC API gives full access to ISO14443-A and
MIFARE Ultralight/NTAG — that's what this app uses. **MIFARE Classic
sectors/keys, DESFire, FeliCa, ISO15693 and other non-Type-2
protocols are detected by the scanner but cannot be read by ANY
external app on stock firmware** (the stock NFC app keeps those
code paths internal). Tag Reader tells you the detected type on
screen rather than pretending. There is also no exported NDEF
library, so the small standard TLV/record parsing is built in.

No credential cloning, no badge copying, no key attacks — by design.

## Controls

Menus and stock screens only; the Read/Write screens are draw-only
status displays. Back returns to the menu from anywhere.

## Honest notes

- Post-forensics architecture: stock GUI modules handle all keys,
  custom views register draw/enter/exit/previous callbacks only, and
  there is **no `view_set_input_callback`** in the binary (verified
  by symbol check). NFC callbacks only copy results and post events;
  all state changes and SD writes happen on the GUI thread.
- **Not yet proven on Onikduls.** It builds clean and passes APPCHK,
  but Donald's load test on the real Flipper is the only proof.
