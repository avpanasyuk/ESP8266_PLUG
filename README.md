# ESP8266_PLUG

Firmware replacement for the SONOFF S31 "smart plug", so it can be controlled over the LAN. Built
with PlatformIO; every library it needs is in `SONOFF_S31/platformio.ini`.

The S31 is a lot of hardware for its price: a mains relay that is easy to reprogram, plus a
CSE7766 voltage / current / power meter.

## One binary serves the whole fleet

`NAME` comes from `netname` in `platformio.ini`, and each unit derives its own identity
`plug-XXYYZZ` from the last three bytes of its MAC at run time — that is its hostname, its mDNS
name, its softAP SSID and its espota target. Nothing is per-unit at compile time.

WiFi credentials are injected from a gitignored `secrets.ini` (`WIFI_DEFAULT_SSID` /
`WIFI_DEFAULT_PASS`); copy `secrets.ini.example`. Leaving them empty strands a freshly flashed
unit in softAP mode.

## Behaviour

If the plug cannot connect to its most recent SSID it opens an access point named after itself
(`plug-XXYYZZ`). Connect to it and browse to `192.168.4.1` — the same home page opens, where the
SSID and password can be set. Credentials are stored in LittleFS and survive a firmware update.

A short press of the hardware button toggles the relay. Holding it for ten seconds erases the
stored credentials and reboots, bringing the unit back on the compile-time default SSID — the
one recovery path that needs no network.

## HTTP API

`http://plug-XXYYZZ/<command>`:

| command | effect |
|---|---|
| *(nothing)* | home page: identity, version, usage, WiFi scan, SSID form, calibration forms |
| `on` / `off` | close / open the relay |
| `read` | `Voltage[V] Current[A] Power[W] Energy[Wh] RelayStatus` |
| `energy_reset` | zero the energy accumulator (nothing else clears it) |
| `set?{Voltage,Current,Power}Factor=x` | multiply that calibration factor by `x` and store it |
| `log` | debug log |
| `update` | upload a firmware image from the browser |
| `reset` | reboot |
| `config?ssid=…&pass=…` | set credentials; answers 400 if either is missing or empty |
| `forget` | erase stored credentials and reboot to the compile-time default |
| `pin?i=n[&set=v][&mode=v]` | read or drive any GPIO — inherited from C_ESP; `i=12` is the relay |
| `fan` | fan-bridge state and tallies; `fan?ssid=…&ip=…&fan=…&key=…` configures, `fan?ssid=` disables, `fan?probe=<hex>[&port=n]` tests TCP to the device from the plug itself, `fan?trace[=clear]` lists the TCP-20320 and ICMP-unreachable packets the plug sent and received on each interface, and every ARP frame, with a TCP checksum check and the raw headers of each connection's first SYN out, SYN in and SYN-ACK in (below) |

## Fan bridge (per unit, off by default)

A plug that powers a device running only its own access point can route a LAN router to it
(`include/FanBridge.hpp`). Configured with `/fan`, stored in LittleFS, so the fleet image is the
same on every plug and inert on a plug without the file.

The network follows the relay. **Relay off** (the device is unpowered): an ordinary fleet plug on
the home network. **Relay on**: the plug scans for the device's SSID while still home, then joins
it as a station with the static `ip` (the device's DHCP is not relied on), raises a softAP
`<plug-name>-fan` on the device's channel with the `key`, and forwards softAP clients to the
device's subnet through lwIP NAPT (layer 3, so TCP stays end to end). A failed join, a lost link,
relay off, or a `/fan` change returns it home.

What it suits: any mains-powered, always-on gadget that offers only its own access point (holographic
LED fans and signs, some cameras, label printers, toys with an "AP-mode only" app) and sits in WiFi
range of the plug. The device becomes reachable from the LAN or a script instead of moving a phone
onto its network, and the plug doubles as its metered power switch. Limits: one device per plug;
throughput well below a direct link (measure it for the device at hand); outbound only — a
connection the device must open toward the LAN, or an inbound port, would need NAPT port maps the
firmware does not set; and any plug reboot opens the relay, powering the device off.

While bridged the plug is off the home network: its name does not reach it, the fleet pull and the
bsd log are skipped, and its HTTP API answers only on the softAP address (`AP_IP` in
`FanBridge.hpp`), through the router. Events in that time reach only `/log`; `/fan` carries the
tallies (`bridges`, `join_fails`, `link_losses`, `scan_wedges`), the NAPT table's use (`napt`) and
free heap. `port0` counts packets sent while the table was full: lwIP then uses source port 0, and
no reply finds its way back. lwIP alone holds a slot for 30 min unless both sides closed
cleanly; the firmware frees it after 20 s of silence once the connection was reset or closed by both
sides, 1 min if closed by one, 10 min if open. The router needs a
static route to the device's /24 via the softAP address and must not take a default route from
the softAP's DHCP. Everything it forwards must leave with its softAP-side address as the source:
NAPT maps a reply back to whatever source it saw, and the plug routes only the softAP /24, so a
router that rewrites the source to its WAN address (OpenWrt fw4 reflection on a port forward to
the device) gets the device's answer bounced as ICMP unreachable — ping still works, TCP does not.
`/fan?probe=<hex>` tests the device from the plug itself, and `/fan?trace` lists each 20320 or
ARP frame with its interface and direction, which shows the source the plug actually received.
Any reboot opens the relay (as on every plug) and so powers the device off.

Power is derived from the meter's CF pulse train rather than its power register, so it stays
continuous down to the meter's ~0.2 W floor. Below that a plug reads zero watts *and* zero amps.

## What the meter actually measures

Datasheet: `\\bsd\packages\DOCS\Electronics\DATASHEETS\Energy Metering\CSE7766.pdf` (Chipsea,
Rev 1.2) — the authority for everything in this section.

**Watts and Wh are ACTIVE power and active energy, power factor included.** CF is defined as the
active-power output, and both published fields are derived from its pulse train, so they are
directly comparable with any real-power reference regardless of the load's PF.

Volts and amps are separate RMS registers with their own coefficients and their own refresh, held
from the last frame that carried an update flag — at low load they can be seconds stale. **Their
product is not field 3 and is not a power factor**; a burst of reads under a steady load gives
`V*I/W` ratios scattering either side of unity, above it included, which is register staleness and
not physics.

Chip accuracy, before the trim below and before the assembled meter's own tolerance: ±1 % on power
above 55 W, ±3 % from 55 W down to 15 W, and an absolute ±1.5 W below that; ±1 % on voltage over
80–260 V; ±1 % on current down to 250 mA. **Below 50 mA the chip cannot measure current at all**
and reports a no-load noise floor of ~38 mA instead — which is why every consumer gates on watts
and never on amps.

## Calibration — two layers, and only the first one is traceable

The CSE7766 is calibrated at the factory against a 1 mΩ shunt and a 1 MΩ divider at 5 A / 220 V,
and it ships those coefficients in every frame. The datasheet is explicit that this covers the
**chip only, not the assembled meter**, so the S31's own shunt and divider tolerance is not
calibrated out.

On top of that the firmware applies per-unit multipliers `ratio.V/C/P`, persisted in EEPROM, whose
compiled-in defaults are `{1.04, 1.04, 1.08}`. **What reference those came from is not recorded** —
the source comment says only that two early plugs agreed. So the 8 % on power is a trim of unknown
provenance, and it, not the chip, sets the floor on how well a plug can be trusted as an
instrument: the chip is spec'd at ±1 % above 55 W. Anyone using a plug as a reference should
decide deliberately whether to keep the trim or return `PowerFactor` to the chip's own number.

Read a unit's live factors with `GET /set` carrying no arguments — every field is absent, nothing
is written, and the handler still reports all three.

To trim one against a reference instrument, enter the ratio of reference to reported value in
the home page's `Current` / `Voltage` / `Power` fields; the multipliers persist in EEPROM. The
field is a multiplier, not the value — so `1.0` is the no-op. Anything that is not a positive
number, or that would push a factor outside the span `setup()` accepts back from EEPROM, is
refused and named in the reply rather than stored; `set` answers each request exactly once,
listing what it did to every factor named plus the resulting three values.

## Fleet log on bsd

Everything the firmware logs is teed to `Debug_log.csv` on the fleet server as well as to the
unit's own `/log`. The server prepends a timestamp and the device name, so a row reads:

    <timestamp>,plug-XXYYZZ,<EVENT>,<key>=<value>,...

| event | fields | meaning |
|---|---|---|
| `BOOT` | `fw` `rev` `reason` `rssi` `md5` | the unit started — and its relay is open, always |
| `FW_UPDATE` | `was` | a fleet pull is about to replace this version |
| `RELAY` | `state` `W` `Wh` | the relay changed; `state` 1 = closed |

`RELAY` rows are emitted on a change of the relay **pin**, not from the handlers, so they catch
every source — `/on`, `/off`, the hardware button, and a direct `/pin?i=12&set=`. `W` is the draw
at the instant of the edge: meaningful on an opening edge (what was cut) and ~0 on a closing one
(nothing is drawn yet). `Wh` is the energy accumulator, and it is what makes the row worth
keeping — subtract the `Wh` on an ON row from the `Wh` on the OFF row that follows it and you
have that interval's consumption, with no uptime arithmetic and no duty-cycle estimate. The
accumulator resets to zero on every boot, so an interval spanning a reboot is not recoverable.

A boot is deliberately not logged as a `RELAY` row: `setup()` always opens the relay, so the row
would carry no information. Its absence carries the information instead — a `RELAY,state=1`
followed by a `BOOT` with no `state=0` between them means that reboot cut a live load.

## Versioning

`FW_VERSION` in `main.cpp` is the single source, and it is a semver in the tree-wide
`MAJOR.MINOR.PATCH` form — **PATCH for a fix, MINOR for a new capability, MAJOR for a breaking
change** such as a `PERSIST_SIG` bump. Not a deploy counter. Bump it in the commit that changes
behaviour, not at upload time, so every build is uniquely identified.

A `static_assert` on the format fails the build if it is not three numeric groups, so the shape
cannot drift.

The version is *not* what triggers a fleet update. It is sent as `x-ESP8266-version` and logged
by the server, but `PullUpdateFromFleetServer` decides by MD5 (`FleetServerOTA.hpp`). A version
collision therefore does not block a rollout here — it only costs a running unit the ability to
say what it is.

`GIT_REV` is injected at build time and appended for display only (`MAJOR.MINOR.PATCH+<short
SHA>`); it is never folded into `FW_VERSION`.

## Updating a deployed unit

Deploy by publishing a new `plug.bin` on the fleet server — each unit pulls it at its next
relay-off window, so a rollout never cuts a live load. Details, and the exception for a unit
old enough to predate self-naming, are in `.claude-memory/`.

A published image is not a one-way door: `fleet_ota_watchdog.py` (C_ESP) runs on bsd every five
minutes and owns the firmware files. An image a device fetches and then fails to confirm within
the confirm window is moved aside as `plug.bin.bad-<n>`, its md5 blacklisted, the last confirmed
image restored, and mail sent — so a build that cannot boot un-deploys itself. It promotes to
`good_md5` only once a device has confirmed it. Check `.fleet_ota_state.json` beside the image to
see which units confirmed what.
