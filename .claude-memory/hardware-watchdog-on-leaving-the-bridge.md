---
name: hardware-watchdog-on-leaving-the-bridge
description: plug-E141A0 rebooted by Hardware Watchdog around the nightly relay-off, when the fan bridge returns home; cause not known
metadata:
  type: project
---

The fleet log has `BOOT ... reason=Hardware Watchdog` for plug-E141A0 at 2026-12-15 23:01:04 and
2026-12-16 23:00:22 ET (fw 6.55.0), just after the scheduler's 23:00 relay-off, when `GoHome()`
returns it to the home WiFi. On 12-11 and 12-14 the same transition logged no reboot. A reboot leaves the
relay open, so nothing lost power, but it zeroes the energy counter. An earlier one, 2026-12-09
16:46, was on 6.52.0. plug-E22C8C had one at 2026-12-09 21:48 and its bridge state was not checked.

**Why:** the cause is unknown; 6.55.1 changed the NAPT table handling, not `GoHome()`, so expect it to persist.
**How to apply:** compare the BOOT reasons after later 23:00 relay-offs before touching `GoHome()`.
Related: [[request-from-SpinningLED-fan-relay]].
