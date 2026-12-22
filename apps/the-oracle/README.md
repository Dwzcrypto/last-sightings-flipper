# The Oracle — Flipper Zero paranormal 8-Ball

Think of a question. The Oracle knows things.

**Install:** copy `The-Oracle.fap` to the Flipper SD card at `apps/Tools/`,
then open Apps → Tools → The Oracle.

**Controls:**
- Title screen: **"ASK. THEN PRESS OK."**
- **OK** — the fog swirls inside the orb for about a second, then one of
  16 ghostly answers appears ("THE SPIRITS SAY YES", "ASK AGAIN AT
  MIDNIGHT", "SOMETHING STANDS BEHIND YOU", "THE VEIL IS THIN — YES", …)
- **OK** again — ask another question
- **Back** — exits from anywhere

**Build notes:** official firmware 1.5.1 SDK (Target 7, API 88.2), APPCHK
PASS. Input comes only through the input-events pubsub → custom events;
the single View registers draw/enter/previous callbacks only — no
`view_set_input_callback` anywhere in the binary (nm-verified). The swirl
animation is a FuriTimer → custom event. No storage writes.

**Status: NOT hardware-proven. Donald's load test on Onikduls is the only proof.**
