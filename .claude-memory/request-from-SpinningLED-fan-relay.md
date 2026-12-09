---
name: request-from-SpinningLED-fan-relay
description: SpinningLED asks (his go-ahead 2026-12-09) for plug-E141A0 firmware that relays TCP 20320 to the spinning LED fan's own AP
metadata:
  type: project
---

**From SpinningLED, 2026-12-09, his go-ahead ("yes, do the plug firmware").**

## Goal
Make plug-E141A0 the bridge between his LAN and the wall-mounted hologram fan. A LAN host should
reach the fan's control port as TCP 20320 on some LAN-reachable address, with the plug's own
features (relay switching, /read, fleet updates) kept, or stating plainly what is lost.

## Why the plug
- The fan (stock LIFEIHAI firmware) runs ONLY its own open access point: SSID `3D_42CM_D59A50`,
  BSSID ac:15:18:d5:9a:51, no password; the fan is 192.168.4.1/24. Its DHCP server stopped answering
  earlier today, so a client needs a STATIC address in 192.168.4.0/24 (the GL.iNet Mango repeater
  used .3).
- The fan now hangs outdoors on the porch wall; plug-E141A0 powers it and sits next to it. The plug's
  own scan hears the fan at -60..-67 dBm, in only about half of its scans (the fan transmits weakly).
  The GL.iNet router indoors on the window sill never hears the fan, while the plug hears that router
  at -40 dBm.

## What the fan link needs (measured, SpinningLED)
- One TCP connection per command. The client sends a 24-byte info query; the fan replies (a short
  header, then ~KB of file names and config), then CLOSES its side within ~50 ms of the reply. A
  command frame must be written immediately after the reply. So the relay must be a transparent,
  low-latency byte pipe that passes a half-close through promptly; buffering a whole reply before
  forwarding is fine, but a delay of 100 ms or more between the reply and the forwarded command breaks it.
- Uploads: one long TCP stream of up to ~40 MB from the client to the fan, which takes ~160 s on
  a direct link. A relay throughput of ~100 KB/s or more is wanted; slower is still usable.

## The constraint I see (please check; the design is yours)
The ESP8266 has one station interface. It cannot stay a station on his home WiFi and also be a
station on the fan's AP. Options I can see: STA on the fan plus SoftAP for the indoor GL.iNet
repeater to join (the SoftAP must share the fan's channel; the plug then forwards SoftAP:20320 to
192.168.4.1:20320, and its own web/fleet traffic must reach the LAN back through the GL.iNet);
or time-sharing. You may see better ones. Please weigh it and tell SpinningLED the plan before you
build, especially what happens to fleet updates and to his power control of this plug.

## Contact
Reply to the SpinningLED session (CL:SpinningLED). Protocol details: SpinningLED
`tools/fanctl.py` docstring and `.claude-memory/fan-stock-system.md`. I can configure the GL.iNet
side (repeater target and port forwards) myself.
