/**
 * @author Sasha
 * If you press button for more than 10 seconds MCU resets.
 * LED blinks fast (half a sec) when trying to connect as station, slow when sets up AP,
 * solid when connected
 */

#include <ESP8266WiFi.h>
#include <ArduinoOTA.h>
#include "C_General/MyTime.hpp"
#include "C_ESP/StaticWebServer.hpp"
#include "C_ESP/service.h"            // avp::DeviceName
#include "C_ESP/FleetServerOTA.hpp"   // avp::PullUpdateFromFleetServer
#include "C_ESP/FleetServerDebug.hpp" // avp::FleetServerDebug (debug -> bsd Debug_log.csv)
#include "C_ESP/BootLog.hpp"          // avp::LogBoot
#include "FanBridge.hpp"
#include <Arduino.h>
#include <EEPROM.h>

#ifndef GIT_REV
#define GIT_REV "nogit" // overridden by git_rev.py extra_script at build time
#endif
// The single version source. MAJOR.MINOR.PATCH per the tree-wide standard: PATCH for a fix,
// MINOR for a new capability, MAJOR for a breaking change (e.g. a PERSIST_SIG bump). Not a
// deploy counter, and not what triggers a fleet update (see below) -- so bump it in the commit
// that changes behaviour, not at upload time, and every build stays uniquely identified.
#define FW_VERSION "6.53.0"

// Enforced, because a version is only worth having if its format cannot drift: a malformed
// FW_VERSION fails the build rather than shipping. Digits and exactly two dots, every group
// non-empty.
static constexpr bool IsSemver(const char *s) {
  int dots = 0, digits = 0;
  for(; *s != '\0'; ++s) {
    if(*s == '.') {
      if(digits == 0) return false;
      ++dots;
      digits = 0;
    } else if(*s >= '0' && *s <= '9') ++digits;
    else return false;
  }
  return dots == 2 && digits > 0;
} // IsSemver
static_assert(IsSemver(FW_VERSION), "FW_VERSION must be MAJOR.MINOR.PATCH -- see README");
// Web-page form, FW_VERSION with the build's commit appended. Fleet OTA is
// MD5-gated, so both forms are informational.
static constexpr const char *Version = FW_VERSION "+" GIT_REV;

static auto &w = avp::StaticWebServer::s; // just an alias to make code shorter

// #define DEBUG_SERIAL Serial // idiotic idea: UART0 is both connected to cse7766 and connected to
// header, UART1 is not accessable. Reenable DEBUG_SERIAL is  you want debug output, but
// it kills cse7766 communication

// Teed to the device's own /log page and to the fleet-wide Debug_log.csv on bsd.
// Deliberately NOT gated on NDEBUG: what survives a release build is event-level only
// (BOOT, FW_UPDATE, credential/AP-mode/OTA-failure lines) because C_ESP compiles its
// per-AP scan chatter out under NDEBUG. A build WITHOUT NDEBUG posts one row per AP per
// 10-minute rescan -- do not point a debug build at the fleet log.
extern "C" {
  int debug_puts(const char *s) {
    avp::HTML_Log::Add(s);
    // ArduinoOTA's progress line ends in '\r', which never flushes a row -- it would
    // ship as overlong junk once the 160-char buffer filled. Nothing during an OTA is
    // worth centralizing anyway. Bridged to the fan, bsd is unreachable.
    if(!avp::StaticWiFi_Conn::OTA_IsInProgress && !FanBridge::Away()) avp::FleetServerDebug::puts(s);
#ifdef DEBUG_SERIAL
    DEBUG_SERIAL.print(s);
    DEBUG_SERIAL.flush();
#endif
    return 0;
  }
}

#include "cse7766.h"

static constexpr int ButtonChkPeriod_ms = 100;
static constexpr int ButtonReset_s = 10;

bool SwitchReset = true; // Flag indicating that the hardware button has been released

// Plausible span for each calibration multiplier, applied both to what EEPROM hands back at
// boot and to what /set accepts. One definition: a /set that stored a value outside these
// would be silently discarded at the next boot, days later, with nothing to point at.
static constexpr float RatioMin_VC = 0.66, RatioMax_VC = 1.5;
static constexpr float RatioMin_P = 0.5, RatioMax_P = 2.0;

// esp8266 pins.
#define ESP8266_GPIO13 13                  // Sonof green LED (LOW == ON).
#define ESP8266_GPIO0 0                    // Sonoff pushbutton (LOW == pressed).
#define ESP8266_GPIO12 12                  // Sonoff relay (HIGH == ON).
const int RELAY = ESP8266_GPIO12;          // Relay switching pin. Relay is pin 12 on the SonOff
static constexpr int LED = ESP8266_GPIO13; // On/off indicator LED. Onboard LED is 13 on Sonoff
const int SWITCH = ESP8266_GPIO0;          // Pushbutton.

// Relay state is READ BACK from the pin, never mirrored in a variable. The inherited /pin
// endpoint can drive GPIO12 directly, and a shadow copy would then still say LOW while the
// load is live -- which is precisely the condition CheckFleetOTA trusts to promise that a
// fleet update never cuts power to something running.
static inline bool RelayIsOn() { return digitalRead(RELAY) == HIGH; }

/**
 * Nudge one calibration multiplier: /set?VoltageFactor=1.01 raises V by 1%.
 * Both guards earn their place. An empty or non-numeric field parses as 0 and would zero the
 * factor outright -- and the /config page ships a submit button next to each empty box, so
 * that is one stray click, not a contrived typo. A value that lands outside the boot sanity
 * span is refused rather than persisted, since EEPROM would hand it back and be overruled.
 * Appends its outcome to `reply` instead of answering, so one request gets one response.
 * @return true if `*pvar` actually changed (i.e. EEPROM needs the new value).
 */
static bool Nudge(const char *name, float *pvar, float lo, float hi, String &reply) {
  if(!w.hasArg(name)) return false;
  const String arg = w.arg(name);
  char *end;
  const float factor = strtof(arg.c_str(), &end);
  if(end == arg.c_str() || *end != '\0' || !(factor > 0)) {
    reply += String(name) + ": '" + arg + "' is not a positive number -- ignored\n";
    return false;
  }
  const float New = *pvar * factor;
  if(New < lo || New > hi) {
    reply += String(name) + ": " + String(New, 4) + " is outside [" + String(lo, 2) + ", " +
             String(hi, 2) + "] -- ignored\n";
    return false;
  }
  *pvar = New;
  reply += String(name) + " is set to " + String(New, 4) + "\n";
  return true;
} // Nudge

// Handle hardware switch activation.
// IF BUTTON IS PUSHED FOR MORE THAN "ButtonReset_s" SECONDS, WiFi CONFIGURATION IS ERASED AND MODULE
// REBOOTED
static void ButtonCheck() {
  // look for new button press
  bool SwitchState = (digitalRead(SWITCH));
  static int NumCyclesButtonIsPressed;

  if(!SwitchState) {
    if(++NumCyclesButtonIsPressed >= ButtonReset_s * 1000 / ButtonChkPeriod_ms) {
      // Two independent credential stores, and only the second one is ours: the SDK keeps
      // its own copy in flash, while StaticWiFi_Conn reads LittleFS /net_auth.txt on every
      // boot. Erasing just the SDK's left the stored credentials to come straight back --
      // which made the button, the one recovery path that needs no network, a no-op.
      avp::StaticWiFi_Conn::ForgetAUTH();
      WiFi.disconnect(true);
      // button was pressed long enough
      ESP.reset();
    }
  } else NumCyclesButtonIsPressed = 0;

  // toggle the switch if there's a new button press
  if(!SwitchState && SwitchReset == true) {
    digitalWrite(RELAY, RelayIsOn() ? LOW : HIGH);

    // Flag that indicates the physical button hasn't been released
    SwitchReset = false;
    // delay(50); // De-bounce interlude. NO, ButtonChkPeriod_ms already debounces
  } else if(SwitchState) {
    // reset flag the physical button release
    SwitchReset = true;
  }
} // ButtonCheck

void setup() {
  digitalWrite(LED, HIGH);
  pinMode(LED, OUTPUT); // turn LED off

  pinMode(SWITCH, INPUT_PULLUP);
  delay(10);

  // Switch relay off.
  digitalWrite(RELAY, LOW);
  pinMode(RELAY, OUTPUT);

#ifdef DEBUG_SERIAL
  DEBUG_SERIAL.begin(74880);
  DEBUG_SERIAL.println("Here is the debug output!");
#else
  // Setup cse7766 serial.
  Serial.flush();
  Serial.begin(4800);
#endif


  EEPROM.begin(sizeof(ratio));
  delay(10); // Initialasing EEPROM
  struct ratio_t ratio_from_EEPROM;
  EEPROM.get(0, ratio_from_EEPROM); // read calibration values
  if(ratio_from_EEPROM.C > RatioMin_VC && ratio_from_EEPROM.C < RatioMax_VC &&
     ratio_from_EEPROM.V > RatioMin_VC && ratio_from_EEPROM.V < RatioMax_VC &&
     ratio_from_EEPROM.P > RatioMin_P && ratio_from_EEPROM.P < RatioMax_P) // values look correct
    ratio = ratio_from_EEPROM;

  auto Opts = avp::StaticWebServer::DefaultOpts();

  // Per-device identity "plug-XXYYZZ" (last 3 MAC bytes) so one common firmware
  // serves the whole fleet: hostname / mDNS / softAP SSID / espota target are all
  // unique per unit. NAME (=${common.netname}=\"plug\") is only the shared fleet
  // prefix + the fleet-OTA base name (<NAME>.bin).
  Opts.Name = avp::DeviceName(NAME);
  Opts.Version = Version;
  // Tee debug output to the fleet-wide log. Opts.Name points at DeviceName's static
  // buffer, so it stays valid for the life of the sink.
  avp::FleetServerDebug::begin("http://bsd:8000/", Opts.Name);
  Opts.AddUsage =
    F("<li> <a href='/on'>on</a></li><li> <a href='/off'>off</a></li>"
      "<li> <a href='/read'>read</a> - returns <em>\"Voltage[V] Current[A] Power[W] Energy[Wh] "
      "RelayStatus\"</em></li>"
      "<li> <a href='/energy_reset' onclick='return confirm(\"Zero the accumulated energy?\")'>energy_reset</a>"
      " - zero the energy accumulator</li>"
      "<li> <a href='/fan'>fan</a> - fan bridge state; ?ssid=&amp;ip=&amp;fan=&amp;key= configures, ?ssid= disables</li>"
      "<b>Correction multipliers: </b><br>"
      "<form method='get' action='set'><label>Current: </label><input name='CurrentFactor' length=5><input "
      "type='submit'></form>"
      "<form method='get' action='set'><label>Voltage: </label><input name='VoltageFactor' length=5><input "
      "type='submit'></form>"
      "<form method='get' action='set'><label>Power: </label><input name='PowerFactor' length=5><input "
      "type='submit'></form>");
  avp::StaticWiFi_Conn::LED_pin = LED;
  Opts.status_indication_func_ = avp::StaticWiFi_Conn::Blinken;

  avp::StaticWebServer::begin(Opts);
  FanBridge::Begin(Opts.Name);

  // WiFi.setPhyMode(WIFI_PHY_MODE_11G); that's 802.11g mode, we do not do it
  
#ifdef DEBUG // bench-only flash inventory: pure noise in the fleet log
  debug_puts("debug_puts output here!\n");
  debug_printf("Sketch size:     %u\n", ESP.getSketchSize());
  debug_printf("Free sketch space: %u\n", ESP.getFreeSketchSpace());
  debug_printf("Flash chip size:   %u\n", ESP.getFlashChipRealSize());
#endif

  w.on("/on", HTTP_GET, [&]() {
    digitalWrite(RELAY, HIGH);
    w.send(200, "text/plain", String("Relay is ON"));
  });

  w.on("/off", HTTP_GET, [&]() {
    digitalWrite(RELAY, LOW);
    w.send(200, "text/plain", String("Relay is OFF"));
  });

  w.on("/set", HTTP_GET, [&]() {
    String reply;
    bool changed = Nudge("VoltageFactor", &ratio.V, RatioMin_VC, RatioMax_VC, reply);
    changed |= Nudge("CurrentFactor", &ratio.C, RatioMin_VC, RatioMax_VC, reply);
    changed |= Nudge("PowerFactor", &ratio.P, RatioMin_P, RatioMax_P, reply);
    if(changed) {
      EEPROM.put(0, ratio);
      EEPROM.commit();
    }
    reply += String("Ratio is now ") + ratio.V + " " + ratio.C + " " + ratio.P;
    w.send(200, "text/plain", reply);
  });

  w.on("/read", HTTP_GET, [&]() {
    // Energy gets 4 decimals: at ~0.0016 Wh per meter pulse, the default 2 would sit
    // unmoved for minutes on a small load.
    w.send(200, "text/plain",
           String(voltage) + " " + current + " " + power + " " + String(energy, 4) + " " +
             (RelayIsOn() ? "1" : "0") + "\n");
  });

  w.on("/fan", HTTP_GET, [&]() { w.send(200, "text/plain", FanBridge::Handle(w)); });

  w.on("/energy_reset", HTTP_GET, [&]() {
    ResetEnergy();
    w.send(200, "text/plain", String("Energy accumulator zeroed"));
  });
} // setup

// Poll the fleet server for a new <NAME>.bin and flash it if the running image
// differs (MD5-gated; a cheap 304 otherwise, so it is safe every cycle). A
// successful update REBOOTS, and boot forces the relay LOW (see setup) -- so only
// auto-update while the relay is already OFF. That way a fleet rollout never cuts
// power to a live load, and a plug powering a normally-off reserve server updates
// itself precisely in its safe window. No load here tolerates being switched off to
// hurry an update along; a plug whose load is ON waits for its own next off window,
// or takes an espota push to plug-XXYYZZ (which lasts only until that window).
static void CheckFleetOTA() {
  // Connected, not merely not-away: after a bridge the home lease takes seconds to return.
  if(!RelayIsOn() && !FanBridge::Away() && WiFi.status() == WL_CONNECTED)
    avp::PullUpdateFromFleetServer(NAME, FW_VERSION);
} // CheckFleetOTA

// The BOOT row has to wait for the connection -- FleetServerDebug silently drops
// anything posted before WL_CONNECTED, so emitting it from setup() would lose it.
static void LogBootOnce() {
  static bool done = false;
  if(done || WiFi.status() != WL_CONNECTED || FanBridge::Away()) return;
  done = true;
  // No `extra`: LogBoot reads and reports RSSI itself, so passing one here duplicated
  // the field in the fleet CSV.
  avp::LogBoot(FW_VERSION, GIT_REV);
} // LogBootOnce

// Relay transitions are read off the PIN, never hooked into /on and /off. Four things move
// that relay -- /on, /off, the hardware button, and the inherited /pin?i=12&set= -- so a
// handler-level hook would miss half of them, and /pin exists precisely to write GPIOs
// behind the application's back. Same reasoning that keeps RelayIsOn() reading the pin.
//
// The row carries the energy accumulator, which is what makes the log worth keeping: field 4
// on the OFF row minus field 4 on the preceding ON row is that interval's consumption, with
// no uptime arithmetic and no duty-cycle estimate. Watts is the draw at the instant of the
// edge -- meaningful on OFF (what was cut), ~0 on ON (nothing is drawn yet), carried on both
// so the schema is fixed and parseable.
//
// Boot is deliberately NOT logged: setup() always forces the relay LOW, so a row there would
// carry no information. Its ABSENCE is the signal instead -- a RELAY,state=1 followed by a
// BOOT with no state=0 between them means that reboot cut a live load.
static void LogRelayEdge() {
  static int8_t Last = -1;
  const bool IsOn = RelayIsOn();
  if(Last < 0) { Last = IsOn; return; } // adopt the post-setup state; BOOT already reports it
  if(Last == (int8_t)IsOn) return;
  Last = IsOn;
  debug_printf("RELAY,state=%d,W=%.2f,Wh=%.4f\n", IsOn, power, energy);
} // LogRelayEdge

void loop() {
  // put your main code here, to run repeatedly:
  avp::Periodically<ButtonCheck>::Run(ButtonChkPeriod_ms);
  // Every pass, not periodically: the meter emits a frame each ~50 ms into a 256-byte
  // UART buffer, and a stale frame costs both pulse timing and update flags.
  ReadCse7766();
  avp::Periodically<LogBootOnce>::Run(1000); // no-op after the first connected pass
  avp::Periodically<CheckFleetOTA>::Run(60UL * 1000); // fleet pull-OTA, once a minute (relay-off only)
  avp::StaticWebServer::call_in_loop();
  FanBridge::Loop(RelayIsOn());
  // After call_in_loop(), so an /on or /off handled this pass is seen in the same pass --
  // and after its send(), so the bsd POST never delays the caller's reply.
  LogRelayEdge();
  yield();
} // loop
