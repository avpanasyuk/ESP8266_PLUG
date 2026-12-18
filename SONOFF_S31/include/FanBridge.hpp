/**
 * @file FanBridge.hpp
 * Routes a LAN-side router to a device that runs only its own open access point (the spinning
 * LED fan), through a plug that powers that device.
 *
 * The plug's network follows its relay. Relay off: the device is unpowered, its AP does not
 * exist, and the plug is an ordinary fleet member on the home network. Relay on: the plug scans
 * for the device's SSID, joins it as a station with a static address, and raises its own softAP;
 * a router joined to that softAP reaches the device through lwIP NAPT. Routing at L3 keeps TCP
 * end to end, so the device's half-close and the client's prompt reply pass as plain packets.
 *
 * The ESP8266 has one station, so while bridged the plug is off the home network: no fleet pull,
 * no bsd log, no mDNS there. Its HTTP API stays reachable on the softAP address. Relay off, a
 * lost device link, or a failed join returns it home.
 *
 * Enabled per unit by a LittleFS file, so the one fleet image serves every plug; a plug without
 * the file never leaves home.
 */
#pragma once
#include <ESP8266WiFi.h>
#include <LittleFS.h>
#include <lwip/napt.h>
#include <gluedebug.h> // phy_capture
#include "C_ESP/StaticWiFi_Conn.hpp"
#include "C_General/Error.hpp"

/// lwIP's NAPT state, a global of ip4.c that no header declares: mirrored from
/// esp82xx-nonos-linklayer patches/napt.patch. Nat::Ready() checks it against the live table.
extern "C" {
struct napt_data {
  struct napt_table *table;
  struct portmap_table *portmap_table;
  int nr_active_tcp, nr_active_udp, nr_active_icmp;
  u16_t list, list_last, free, napt_max;
  u8_t portmap_max;
};
extern struct napt_data *napt_data;
}

namespace FanBridge {
  using WiFiConn = avp::StaticWiFi_Conn;

  static constexpr const char *ConfigFile = "/fan_bridge.txt";
  static const IPAddress AP_IP(192, 168, 5, 1), Mask24(255, 255, 255, 0);
  // Sized for a handful of concurrent TCP sessions from one router, not a general NAT.
  static constexpr uint16_t NaptEntries = 64;
  static constexpr uint8_t NaptPortmaps = 1;
  // The device's AP shows in only about half of the scans, and appears anywhere from ~25 s to
  // minutes after power-on: scan often at first, then back off.
  static constexpr uint32_t ScanFast_ms = 15UL * 1000, ScanSlow_ms = 2UL * 60 * 1000;
  static constexpr uint32_t ScanFastFor_ms = 10UL * 60 * 1000;
  static constexpr uint32_t Join_ms = 20UL * 1000, LinkLoss_ms = 30UL * 1000;
  // A filtered all-channel scan takes 2-4 s. While one runs the WiFi state machine is suspended,
  // and with it its own wedged-scan watchdog, so this one has to stand in for it.
  static constexpr uint32_t ScanBudget_ms = 15UL * 1000;

  inline const char *Name = "";
  inline String FanSSID, Key;
  inline IPAddress OwnIP, FanIP;

  enum class State_t : uint8_t { HOME, SEEKING, JOINING, BRIDGED };
  inline State_t State = State_t::HOME;
  inline uint32_t SeekStart_ms, LastScan_ms, StateSince_ms, LinkDownSince_ms;
  inline bool Scanning = false, NaptReady = false, SoftApUp = false;
  // Events while away never reach the fleet log, so /fan carries the tallies.
  inline uint16_t Bridges = 0, JoinFails = 0, LinkLosses = 0, ScanWedges = 0;
  inline int32_t FanChannel = 0, FanRSSI = 0;
  inline uint8_t FanBSSID[6];
  inline WiFiSleepType_t SleepAtHome = WIFI_MODEM_SLEEP;

  inline bool Enabled() { return FanSSID.length() != 0; }
  /// Off the home network, or leaving it: bsd is unreachable, so the fleet pull and the log tee
  /// must not try (a POST to an unresolvable host blocks loop() for its timeout).
  inline bool Away() { return State == State_t::JOINING || State == State_t::BRIDGED; }

  inline const char *StateName() {
    switch(State) {
    case State_t::HOME: return "home";
    case State_t::SEEKING: return "seeking";
    case State_t::JOINING: return "joining";
    case State_t::BRIDGED: return "bridged";
    }
    return "?";
  } // StateName

  /// Keeps dead connections from filling the NAPT table. The library holds a TCP entry for 30 min
  /// after its last packet unless both FINs were acknowledged; it records a RST but ignores it. A
  /// device that answers SYN-ACK and then resets, or dies mid-connection, so costs a slot for
  /// 30 min per attempt, and with no slot free the library sends each new SYN from port 0.
  /// The library runs in the SDK's lwIP context and this in loop(): they never preempt each other.
  namespace Nat {
    inline uint32_t PortZero = 0; // packets sent with no slot free
    // Silence that ends a connection the library would keep for 30 min. A half-closed one may still
    // be waiting for its answer; an open one may be a device that hung without a word.
    constexpr uint32_t HalfClosed_ms = 60UL * 1000, Open_ms = 10UL * 60 * 1000;

    /// The mirrored layout reads back what ip_napt_init() was given.
    inline bool Ready() {
      return napt_data && napt_data->table && napt_data->napt_max == NaptEntries &&
             napt_data->portmap_max == NaptPortmaps;
    } // Ready

    /// Calls f on every entry in use; returns their number.
    template <typename F>
    uint16_t ForEach(F f) {
      uint16_t n = 0;
      if(!Ready()) return n;
      for(uint16_t i = napt_data->list; i < NaptEntries && n < NaptEntries; i = napt_data->table[i].next, ++n)
        f(napt_data->table[i]);
      return n;
    } // ForEach

    inline uint16_t Used() {
      return ForEach([](napt_table &) {});
    } // Used

    /// Without `synack` the library frees an entry 20 s after its last packet, at the next lookup.
    /// The other flags go too, so a new connection reusing the client port starts clean. The flags
    /// feed only that timeout: clearing them never changes how a packet is matched or rewritten.
    inline void Retire(napt_table &t) { t.synack = t.rst = t.fin1 = t.fin2 = t.finack1 = t.finack2 = 0; }

    /// Reset, or closed by both sides: over, only stragglers to come.
    inline bool Over(const napt_table &t) { return t.rst || (t.fin1 && t.fin2); }

    inline void RetireDead() {
      const uint32_t now = sys_now();
      ForEach([now](napt_table &t) {
        if(t.proto != IP_PROTO_TCP) return;
        if(Over(t) || now - t.last > (t.fin1 || t.fin2 ? HalfClosed_ms : Open_ms)) Retire(t);
      });
    } // RetireDead

    /// A client SYN about to reach the library, which reuses an entry with the same source but
    /// keeps its flags: the new connection must not inherit the old one's end.
    /// @param src, sport in network order
    inline void OnClientSyn(uint32_t src, uint16_t sport) {
      ForEach([=](napt_table &t) {
        if(t.proto == IP_PROTO_TCP && t.src == src && t.sport == sport && (t.rst || t.fin1 || t.fin2)) Retire(t);
      });
    } // OnClientSyn

    /// Every entry goes at the next lookup: nothing from before a join survives it.
    inline void RetireAll() {
      const uint32_t old = sys_now() - IP_NAPT_TIMEOUT_MS_TCP_DISCON - 1;
      ForEach([old](napt_table &t) {
        Retire(t);
        t.last = old;
      });
    } // RetireAll
  } // namespace Nat

  inline void SetState(State_t s) {
    State = s;
    StateSince_ms = millis();
    debug_printf("FAN,state=%s\n", StateName());
  } // SetState

  /// One rule for /fan and for the file on disk: nullptr if acceptable, else why not.
  inline const char *Invalid(const String &ssid, const String &own_s, const String &fan_s, const String &key,
                             IPAddress &own, IPAddress &fan) {
    if(ssid.length() == 0 || ssid.length() > 32) return "ssid must be 1-32 chars";
    // The file is one field per line.
    for(const String *f : {&ssid, &key})
      for(char c : *f)
        if(c == '\n' || c == '\r') return "ssid and key must not contain line breaks";
    if(!own.fromString(own_s) || !fan.fromString(fan_s)) return "ip and fan must be IPv4 addresses";
    if(key.length() != 0 && (key.length() < 8 || key.length() > 63)) return "key must be empty or 8-63 chars";
    const uint32_t m = Mask24;
    if((uint32_t)own == (uint32_t)fan || ((uint32_t)own & m) != ((uint32_t)fan & m) ||
       ((uint32_t)own & m) == ((uint32_t)AP_IP & m))
      return "ip and fan must differ, share one /24, and stay off the softAP's /24";
    return nullptr;
  } // Invalid

  inline void Load() {
    FanSSID = Key = "";
    File f = LittleFS.open(ConfigFile, "r");
    if(!f) return;
    String ssid = f.readStringUntil('\n'), own = f.readStringUntil('\n'), fan = f.readStringUntil('\n');
    String key = f.readStringUntil('\n');
    ssid.trim(), own.trim(), fan.trim(), key.trim();
    if(const char *why = Invalid(ssid, own, fan, key, OwnIP, FanIP)) {
      debug_printf("FAN,config refused (%s) -- bridge disabled\n", why);
      return;
    }
    Key = key;
    // Here, on the home network, where a failure reaches the fleet log (from /fan; a boot-time
    // failure precedes the connection and reaches only /log and /fan); a bridge without NAPT
    // would only blackhole the router. The table is allocated once and kept.
    if(!NaptReady) {
      err_t r = ip_napt_init(NaptEntries, NaptPortmaps);
      NaptReady = r == ERR_OK;
      if(!NaptReady) {
        debug_printf("FAN,ip_napt_init failed %d -- bridge disabled\n", (int)r);
        return;
      }
    }
    FanSSID = ssid;
  } // Load

  /// Back to the home network: the inverse of Join(), then the WiFi state machine rejoins.
  inline void GoHome() {
    ip_napt_enable_no(SOFTAP_IF, 0);
    // softAP() keeps any non-zero address, so the state machine's recovery portal would come up
    // on the bridge's subnet. softAPConfig() enables the AP itself: before the disconnect.
    WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), Mask24);
    WiFi.softAPdisconnect(true);
    WiFi.disconnect(false);
    WiFiConn::SetMode(WIFI_STA);
    WiFi.config(0U, 0U, 0U); // back to DHCP
    if(!WiFi.setSleepMode(SleepAtHome)) debug_puts("FAN,sleep mode restore FAILED\n");
    WiFiConn::Resume(true);
  } // GoHome

  inline void Join() {
    WiFi.disconnect(false);
    WiFiConn::SetMode(WIFI_AP_STA);
    // The device's DHCP server does not answer, and its address doubles as the gateway only so
    // that lwIP accepts the config; nothing is routed beyond it.
    if(!WiFi.config(OwnIP, FanIP, Mask24)) debug_puts("FAN,static config FAILED\n");
    WiFi.softAPConfig(AP_IP, AP_IP, Mask24);
    // Raised on the device's channel from the start: the softAP follows the station, and the
    // ESP8266 announces no channel switch, so a client that joined elsewhere would be dropped.
    // Without it there is nothing to bridge to: JOINING then fails the join rather than claim one.
    SoftApUp = WiFi.softAP(String(Name) + "-fan", Key.length() ? Key.c_str() : nullptr, FanChannel);
    if(!SoftApUp) debug_printf("FAN,softAP start FAILED ch=%d\n", (int)FanChannel);
    // Modem sleep defers each frame to a DTIM beacon, ~100 ms; the device's ~50 ms half-close
    // window does not survive that.
    if(!WiFi.setSleepMode(WIFI_NONE_SLEEP)) debug_puts("FAN,NONE_SLEEP FAILED\n");
    WiFi.begin(FanSSID.c_str(), nullptr, FanChannel, FanBSSID);
    SetState(State_t::JOINING);
  } // Join

  /// Packet trace for /fan?trace: every IP packet the plug sends, forwarded or its own, leaves
  /// through netif->output, after NAPT has rewritten it. Records TCP to or from `Port` and any
  /// ICMP destination-unreachable. The NAPT table itself is static inside the lwIP library.
  /// output runs in the SDK's lwIP context and /fan in loop(): they never preempt each other.
  namespace Trace {
    struct Ev_t {
      uint32_t ms, src, dst;
      uint16_t sp, dp;
      uint8_t ifn, proto, flags; // TCP flags, the ICMP type, or the ARP opcode
      uint8_t csum;              // TCP checksum: 0 bad, 1 good, 2 segment not all in this pbuf
      bool in, ok;               // received; ok false = the glue had no pbuf, frame dropped
    };
    constexpr uint8_t ArpProto = 0xFE; // Ev_t::proto for an ARP frame
    constexpr uint8_t N = 40;
    inline Ev_t Ring[N];
    inline uint32_t Count = 0; // all recorded, the ring keeps the last N
    inline uint16_t Port = 20320;
    inline netif_output_fn Orig[2] = {nullptr, nullptr};
    /// Raw IP+TCP headers of the first SYN out, SYN in and SYN-ACK in of each connection
    /// (retransmits skipped): a client SYN before and after NAPT, and the device's answer.
    constexpr uint8_t NS = 6, SynBytes = 64;
    inline uint8_t Syn[NS][SynBytes], SynLen[NS];
    inline uint32_t SynCount = 0;
    inline uint16_t Last[3] = {0, 0, 0}; // port last dumped, per stream

    /// One's-complement sum over the pseudo-header and the segment; 0xFFFF means it checks.
    inline uint8_t TcpChecksumOK(const uint8_t *h, uint8_t hl, uint16_t len) {
      const uint16_t total = h[2] << 8 | h[3];
      if(total > len || total < hl + 20) return 2;
      const uint16_t tl = total - hl;
      uint32_t s = 0;
      for(uint8_t i = 12; i < 20; i += 2) s += h[i] << 8 | h[i + 1];
      s += IP_PROTO_TCP + tl;
      const uint8_t *t = h + hl;
      for(uint16_t i = 0; i + 1 < tl; i += 2) s += t[i] << 8 | t[i + 1];
      if(tl & 1) s += t[tl - 1] << 8;
      while(s >> 16) s = (s & 0xFFFF) + (s >> 16);
      return s == 0xFFFF;
    } // TcpChecksumOK

    inline Ev_t &Next(uint8_t ifn, bool in, bool ok) {
      Ev_t &e = Ring[Count++ % N];
      e.ms = millis();
      e.ifn = ifn, e.in = in, e.ok = ok, e.sp = e.dp = 0, e.csum = 2;
      return e;
    }

    /// `h` is an IPv4 header with `len` bytes behind it.
    inline void Note(uint8_t ifn, bool in, bool ok, const uint8_t *h, uint16_t len) {
      if(len < 20) return;
      if((h[0] >> 4) != 4) return;
      const uint8_t hl = (h[0] & 15) * 4, proto = h[9];
      if(hl < 20) return;
      uint16_t sp = 0, dp = 0;
      uint8_t flags, csum = 2;
      if(proto == IP_PROTO_TCP) {
        if(len < hl + 14) return;
        sp = h[hl] << 8 | h[hl + 1];
        dp = h[hl + 2] << 8 | h[hl + 3];
        flags = h[hl + 13];
        if(!in && sp == 0) ++Nat::PortZero;
        if(in && ifn == SOFTAP_IF && (flags & 0x12) == 2) {
          uint32_t src;
          memcpy(&src, h + 12, 4);
          Nat::OnClientSyn(src, lwip_htons(sp));
        }
        if(sp != Port && dp != Port) return;
        csum = TcpChecksumOK(h, hl, len);
        // One slot per connection and stream (SYN out, SYN in, SYN-ACK in), keyed on the
        // client-side port (the mapped one beyond NAPT), so retransmits do not crowd the dump.
        const uint8_t stream = !in ? 0 : (flags & 0x10) ? 2 : 1;
        const uint16_t cport = stream == 2 ? dp : sp;
        if((flags & 2) && cport != Last[stream]) {
          Last[stream] = cport;
          const uint8_t k = SynCount++ % NS;
          SynLen[k] = len < SynBytes ? len : SynBytes;
          memcpy(Syn[k], h, SynLen[k]);
        }
      } else if(proto == IP_PROTO_ICMP) {
        if(len < hl + 1 || h[hl] != 3) return;
        flags = h[hl];
      } else return;
      Ev_t &e = Next(ifn, in, ok);
      memcpy(&e.src, h + 12, 4);
      memcpy(&e.dst, h + 16, 4);
      e.sp = sp, e.dp = dp, e.proto = proto, e.flags = flags, e.csum = csum;
    } // Note

    template <uint8_t I>
    err_t Out(struct netif *n, struct pbuf *p, const ip4_addr_t *a) {
      Note(I, false, true, (const uint8_t *)p->payload, p->len);
      return Orig[I](n, p, a);
    }

    /// The glue's link-level tap (lwip-esp.c): every Ethernet frame the SDK hands up, before
    /// lwIP, with success false when no pbuf could be allocated for it; and every frame sent.
    /// Received IPv4 and both directions of ARP are recorded; IP going out comes from Out().
    inline void Phy(int ifn, const char *data, size_t len, int out, int success) {
      if(len < 14) return;
      const uint8_t *f = (const uint8_t *)data;
      const uint16_t type = f[12] << 8 | f[13];
      if(type == 0x0800 && !out) Note(ifn, true, success, f + 14, len - 14);
      else if(type == 0x0806 && len >= 14 + 28) {
        const uint8_t *a = f + 14;
        Ev_t &e = Next(ifn, !out, success);
        memcpy(&e.src, a + 14, 4); // sender IP
        memcpy(&e.dst, a + 24, 4); // target IP
        e.proto = ArpProto, e.flags = a[7];
      }
    } // Phy

    /// Idempotent; re-wraps if anything ever resets the pointer.
    inline void Arm() {
      phy_capture = Phy;
      for(netif *n = netif_list; n; n = n->next) {
        if(n->num > SOFTAP_IF) continue;
        const netif_output_fn want = n->num == STATION_IF ? Out<STATION_IF> : Out<SOFTAP_IF>;
        if(n->output && n->output != want) {
          Orig[n->num] = n->output;
          n->output = want;
        }
      }
    } // Arm

    inline String Report() {
      String r = String("trace port=") + Port + " recorded=" + Count + " now_ms=" + millis() + "\n";
      for(uint32_t i = Count > N ? Count - N : 0; i < Count; ++i) {
        const Ev_t &e = Ring[i % N];
        r += String(e.ms) + (e.ifn == STATION_IF ? " sta" : " ap") + (e.in ? "< " : "> ");
        if(e.proto == ArpProto) {
          r += String("ARP ") + (e.flags == 1 ? "who-has " : e.flags == 2 ? "reply " : "op? ") +
               IPAddress(e.dst).toString() + " from " + IPAddress(e.src).toString();
          if(!e.ok) r += " NOT-DELIVERED";
          r += "\n";
          continue;
        }
        r += IPAddress(e.src).toString() + ":" + e.sp + " > " + IPAddress(e.dst).toString() + ":" + e.dp;
        if(!e.ok) r += " NOT-DELIVERED";
        if(e.proto == IP_PROTO_ICMP) r += String(" ICMP unreach");
        else {
          r += " ";
          const char *fl = "FSRPAU";
          for(uint8_t b = 0; b < 6; ++b)
            if(e.flags & (1 << b)) r += fl[b];
          r += e.csum == 1 ? " csum=ok" : e.csum == 0 ? " csum=BAD" : " csum=?";
        }
        r += "\n";
      }
      for(uint32_t i = SynCount > NS ? SynCount - NS : 0; i < SynCount; ++i) {
        const uint8_t k = i % NS;
        char hex[2 * SynBytes + 1];
        for(uint8_t j = 0; j < SynLen[k]; ++j) sprintf(hex + 2 * j, "%02x", (unsigned)Syn[k][j]);
        hex[2 * SynLen[k]] = 0;
        r += String("syn ") + hex + "\n";
      }
      return r;
    } // Report
  } // namespace Trace

  /// False if NAPT would not enable: the caller treats that as a failed join.
  inline bool StartBridge() {
    if(ip_napt_enable_no(SOFTAP_IF, 1) != ERR_OK) return false; // the table exists: Load()
    Nat::RetireAll();
    Trace::Arm();
    LinkDownSince_ms = 0;
    ++Bridges;
    SetState(State_t::BRIDGED);
    return true;
  } // StartBridge

  /// The scanner is borrowed from the WiFi state machine for the scan only: its own rescan
  /// would read, and delete, these results.
  inline void Seek(bool RelayOn) {
    // The core hands the SDK this pointer as is; a /fan write must not free it mid-scan.
    static char ScanSSID[33];
    if(Scanning) {
      int16_t n = WiFi.scanComplete();
      if(n == WIFI_SCAN_RUNNING) {
        if(millis() - LastScan_ms < ScanBudget_ms) return;
        // Wedged. scanDelete does not clear the ESP8266 scanning flag, so hand the radio back
        // with a rescan: the state machine's own watchdog then reboots if the wedge persists,
        // and a reboot lands home with the relay open.
        ++ScanWedges;
        debug_puts("FAN,scan wedged -- radio returned\n");
        WiFi.scanDelete();
        Scanning = false;
        WiFiConn::Resume(true);
        return;
      }
      Scanning = false;
      int best = -1;
      for(int i = 0; i < n; ++i)
        if(Enabled() && WiFi.SSID(i) == FanSSID && (best < 0 || WiFi.RSSI(i) > WiFi.RSSI(best))) best = i;
      if(best >= 0) {
        FanChannel = WiFi.channel(best);
        FanRSSI = WiFi.RSSI(best);
        memcpy(FanBSSID, WiFi.BSSID(best), sizeof(FanBSSID));
      }
      WiFi.scanDelete();
      // Relay opened during the scan: no point leaving home for a device losing power.
      if(best >= 0 && RelayOn) Join(); // keeps the state machine suspended
      else WiFiConn::Resume(false);
      return;
    }
    const uint32_t every = millis() - SeekStart_ms < ScanFastFor_ms ? ScanFast_ms : ScanSlow_ms;
    if(millis() - LastScan_ms < every) return;
    // Only from a settled state machine: a scan of its own, or a join in flight, owns the radio.
    if(WiFiConn::OTA_IsInProgress) return;
    if(WiFiConn::ConnStatus != WiFiConn::Status_t::CONNECTED && WiFiConn::ConnStatus != WiFiConn::Status_t::AP_MODE)
      return;
    LastScan_ms = millis();
    WiFiConn::Suspend();
    strlcpy(ScanSSID, FanSSID.c_str(), sizeof(ScanSSID));
    WiFi.scanNetworks(true, false, 0, (uint8_t *)ScanSSID);
    Scanning = true;
  } // Seek

  /// Once in setup(), after the web server has mounted LittleFS.
  inline void Begin(const char *DeviceName) {
    Name = DeviceName;
    // Once: re-reading it at each join would bake in NONE_SLEEP after a failed restore.
    SleepAtHome = WiFi.getSleepMode();
    Load();
  } // Begin

  /// Every loop pass.
  inline void Loop(bool RelayOn) {
    switch(State) {
    case State_t::HOME:
      if(Enabled() && RelayOn) {
        SeekStart_ms = millis();
        LastScan_ms = millis() - ScanFast_ms; // first scan on this pass
        SetState(State_t::SEEKING);
      }
      break;
    case State_t::SEEKING:
      // A scan in flight finishes first: it holds the state machine suspended. Disabled by /fan
      // mid-scan is the same exit as relay off.
      if((!RelayOn || !Enabled()) && !Scanning) SetState(State_t::HOME);
      else Seek(RelayOn);
      break;
    case State_t::JOINING:
      if(WiFi.status() == WL_CONNECTED && RelayOn && SoftApUp && StartBridge()) break;
      if(WiFi.status() == WL_CONNECTED || !RelayOn || millis() - StateSince_ms > Join_ms) {
        if(RelayOn) ++JoinFails;
        debug_printf("FAN,join failed status=%d\n", (int)WiFi.status());
        GoHome();
        SetState(RelayOn ? State_t::SEEKING : State_t::HOME);
      }
      break;
    case State_t::BRIDGED:
      avp::Periodically<Nat::RetireDead>::Run(1000);
      if(WiFi.status() == WL_CONNECTED) LinkDownSince_ms = 0;
      else if(LinkDownSince_ms == 0) LinkDownSince_ms = millis() | 1;
      if(!RelayOn || (LinkDownSince_ms && millis() - LinkDownSince_ms > LinkLoss_ms)) {
        if(RelayOn) ++LinkLosses;
        debug_printf("FAN,leaving relay=%d link=%d\n", RelayOn, (int)WiFi.status());
        GoHome();
        if(RelayOn) SeekStart_ms = millis(), LastScan_ms = millis();
        SetState(RelayOn ? State_t::SEEKING : State_t::HOME);
      }
      break;
    }
  } // Loop

  /// TCP to the device from the plug's own station address, outside NAPT: separates a device
  /// that does not answer from a bridge that does not forward. Sends `hex`, then reads for up
  /// to 2 s or until the device closes. Blocks loop() for up to ~5 s (the meter goes stale for
  /// that long): a one-shot diagnostic, never a poll.
  inline String Probe(const String &hex, long port) {
    if(State != State_t::BRIDGED) return "probe: not bridged\n";
    if(port < 1 || port > 65535) return "probe: port must be 1-65535\n";
    if(hex.length() % 2 || hex.length() > 512) return "probe: hex must be an even number of digits, <= 256 bytes\n";
    uint8_t out[256];
    size_t n = 0;
    for(size_t i = 0; i < hex.length(); i += 2) {
      if(!isxdigit((unsigned char)hex[i]) || !isxdigit((unsigned char)hex[i + 1])) return "probe: not hex\n";
      const char b[3] = {hex[i], hex[i + 1], 0};
      out[n++] = (uint8_t)strtoul(b, nullptr, 16);
    }
    WiFiClient c;
    c.setTimeout(3000); // the connect timeout, ms
    String r = String("probe ") + FanIP.toString() + ":" + port;
    uint32_t t0 = millis();
    // A refused SYN fails in milliseconds, an ignored one takes the whole timeout.
    if(!c.connect(FanIP, (uint16_t)port)) return r + " connect FAILED after " + (millis() - t0) + " ms\n";
    c.setNoDelay(true); // only effective after connect()
    r += String(" connect_ms=") + (millis() - t0);
    size_t sent = n ? c.write(out, n) : 0;
    r += String(" sent=") + sent;
    uint32_t t1 = millis(), first_ms = 0, closed_ms = 0;
    bool closed = false; // closed_ms can legitimately be 0
    size_t got = 0;
    char head[65] = "";
    while(millis() - t1 < 2000) {
      int a = c.available();
      if(a > 0) {
        if(!got) first_ms = millis() - t1;
        uint8_t buf[128];
        int k = c.read(buf, min(a, (int)sizeof(buf)));
        for(int i = 0; i < k && got + i < 32; ++i) sprintf(head + 2 * (got + i), "%02x", (unsigned)buf[i]);
        got += k;
      } else if(!c.connected()) {
        closed_ms = millis() - t1;
        closed = true;
        break;
      } else delay(1);
    }
    c.stop();
    r += String(" got=") + got;
    if(got) r += String(" first_ms=") + first_ms + " head=" + head;
    r += closed ? String(" peer_closed_ms=") + closed_ms : String(" peer_open_at_2s");
    return r + "\n";
  } // Probe

  /// GET /fan reports; /fan?ssid=<SSID>&ip=<own>&fan=<device>&key=<softAP key> enables (all
  /// four, key 8-63 chars or empty for an open softAP); /fan?ssid= disables. A change drops a
  /// running bridge (home first); with the relay still on it re-seeks under the new settings.
  /// /fan?probe=<hex>[&port=N] runs Probe() (port defaults to 20320).
  inline String Handle(ESP8266WebServer &s) {
    String r;
    if(s.hasArg("trace")) {
      if(s.arg("trace") == "clear") {
        Trace::Count = Trace::SynCount = 0;
        memset(Trace::Last, 0, sizeof(Trace::Last));
        r += "trace cleared\n";
      } else r += Trace::Report();
    }
    if(s.hasArg("probe")) r += Probe(s.arg("probe"), s.hasArg("port") ? s.arg("port").toInt() : 20320);
    if(s.hasArg("ssid")) {
      String ssid = s.arg("ssid"), key = s.arg("key");
      IPAddress own, fan;
      bool changed = false; // a refused request leaves a running bridge alone
      if(ssid.length() == 0) {
        LittleFS.remove(ConfigFile);
        FanSSID = "";
        changed = true;
        r += "bridge disabled\n";
      } else if(const char *why = Invalid(ssid, s.arg("ip"), s.arg("fan"), key, own, fan))
        r += String("refused: ") + why + "\n";
      else {
        File f = LittleFS.open(ConfigFile, "w");
        if(!f) r += "refused: cannot write config\n";
        else {
          const size_t want = ssid.length() + own.toString().length() + fan.toString().length() + key.length() + 4;
          const size_t wrote =
            f.printf("%s\n%s\n%s\n%s\n", ssid.c_str(), own.toString().c_str(), fan.toString().c_str(), key.c_str());
          f.close();
          Load();
          changed = true;
          if(wrote != want) r += "config write short -- ";
          r += Enabled() ? "bridge configured\n" : "bridge NOT enabled -- see /log\n";
        }
      }
      // A scan in flight holds the state machine; SEEKING finishes it before reacting.
      if(changed && Away()) {
        GoHome();
        SetState(State_t::HOME);
      } else if(changed && State == State_t::SEEKING && !Scanning) SetState(State_t::HOME);
    }
    r += String("state=") + StateName() + " since_s=" + (millis() - StateSince_ms) / 1000;
    if(Enabled())
      r += String(" ssid=") + FanSSID + " ip=" + OwnIP.toString() + " fan=" + FanIP.toString() +
           " softap=" + Name + "-fan@" + AP_IP.toString() + (Key.length() ? " (WPA2)" : " (open)");
    else r += " disabled";
    if(FanChannel) r += String(" last_ch=") + FanChannel + " last_rssi=" + FanRSSI;
    if(State == State_t::BRIDGED)
      r += String(" rssi=") + WiFi.RSSI() + " ap_clients=" + WiFi.softAPgetStationNum();
    r += String(" bridges=") + Bridges + " join_fails=" + JoinFails + " link_losses=" + LinkLosses +
         " scan_wedges=" + ScanWedges + " napt=" + Nat::Used() + "/" + NaptEntries + " port0=" + Nat::PortZero + " heap=" + ESP.getFreeHeap() + "\n";
    return r;
  } // Handle
} // namespace FanBridge
