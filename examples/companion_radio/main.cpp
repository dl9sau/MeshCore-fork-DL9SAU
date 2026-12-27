#include <Arduino.h>   // needed for PlatformIO
#include <Mesh.h>
#include "MyMesh.h"

#if defined(ESP32) && !defined(WIFI_SSID)
  #include <WiFi.h>
  #include <esp_wifi.h>
#endif

// Wunschliste 53 (2026-06-14): Hardware-Watchdog. Schuetzt vor Hang im
// loop() (Memory-Corruption, Stack-Overflow, infinite Callback-Loop) --
// loest dann Panic-Reboot statt 'tot im Feld'.
// Aktivierung gated von Pref watchdog_mode (Default off) -- Stage 1+2
// nach Aenderung 2026-06-14: ESP32 TWDT + NRF52 nrfx_wdt.
// Aktivierung am Ende vom ersten loop() (nicht setup()), damit BLE/
// LoRa/Sensor-Init nicht durch falsche Pet-Annahmen reboot triggern
// koennen -- Meshtastic-Pattern.
#ifndef WATCHDOG_TIMEOUT_S
  #define WATCHDOG_TIMEOUT_S 90   // 90s: Meshtastic-bewaehrt. LoRa-TX
                                  // ~10s + flash + Margin -- async
                                  // Companion-Ops blockieren loop() eh
                                  // nicht. Override -D moeglich.
#endif
#ifndef WATCHDOG_SKIP_WIN_MS
  #define WATCHDOG_SKIP_WIN_MS (10UL * 60UL * 1000UL)  // 10 min Skip-
                                    // Window wenn letzter Reset WDT war.
                                    // Schuetzt vor Boot-Loop und gibt
                                    // dem User Zeit das Log anzuschauen.
#endif

#if defined(ESP32)
  #include "esp_task_wdt.h"
#endif
#if defined(NRF52_PLATFORM)
  // HAL-only (header-inline). nrfx_wdt-Driver waere die High-Level-API,
  // braucht aber dass nrfx_wdt.c im Build inkludiert wird (Meshtastic
  // umgeht das mit '#include <nrfx_wdt.c>'). HAL ist direkter +
  // ausreichend fuer unser One-Channel-Pet-Pattern.
  #include "nrf_wdt.h"
  #include <nrf_soc.h>
  #include <nrf_sdm.h>
  // 2026-06-15: 'dfu'-CLI fuer NRF52 (SenseCap T1000E etc.). Spart die
  // fehlertraechtige Reset-Button-Doppelklick-Sequenz beim Firmware-
  // Update. enterUf2Dfu()/enterSerialDfu() von Adafruit-nRF52 wiring.h:
  // setzt GPREGRET-Magic + NVIC_SystemReset -> Bootloader landet im
  // DFU-Mode statt App-Start. Mechanismus von Meshtastic uebernommen.
  extern "C" void enterUf2Dfu(void);
  extern "C" void enterSerialDfu(void);
  // 2026-06-15 BUGFIX: SenseCap T1000E hing nach Flash in early boot.
  // Root cause: NRF_POWER->RESETREAS direkt zu lesen+clearen ist
  // erlaubt SOLANGE SoftDevice noch NICHT aktiv ist. Wenn wir's spaeter
  // in setup() versuchen (nach board.begin() -> Bluefruit/SoftDevice
  // aktiv), gibt's HardFault -> Reboot-Loop -> BLE nie sichtbar.
  // Fix: Pre-SoftDevice-Capture via Constructor-Priority 101 (laeuft
  // vor SystemInit (102) und vor C++-Constructors). Pattern stammt
  // aus src/helpers/NRF52Board.cpp. Spaeter im map-Code lesen wir nur
  // diese Variable; das Clear muss SoftDevice-safe sein (SVC oder
  // direkt -- je nach Status).
  uint32_t s_nrf52_resetreas_captured = 0;   // extern accessible (kein static)
  // DL9SAU 2026-06-20: GPREGRET als Shutdown-Sentinel. shutdown CLI
  // setzt 0xAB vor powerOff. Beim Boot: wenn 0xAB UND !isExternalPowered
  // -> wieder powerOff (war ein Shutdown + USB-Pull, COLD-Wake nicht
  // ueber RESETREAS-Bits detektierbar). Wert wird beim Boot gecleart.
  static uint8_t s_nrf52_gpregret_captured = 0;
  static void __attribute__((constructor(101)))
              wdtCaptureResetReason(void) {
    s_nrf52_resetreas_captured = NRF_POWER->RESETREAS;
    s_nrf52_gpregret_captured  = NRF_POWER->GPREGRET;
  }
  static const uint8_t GPREGRET_SHUTDOWN_PENDING = 0xAB;
#endif

// Reset-Reason Mapping (Plattform-uebergreifend einheitlich):
enum WdtResetKind : uint8_t {
  WDT_RESET_UNKNOWN  = 0,
  WDT_RESET_COLD     = 1,  // power-on, BOR
  WDT_RESET_WARM     = 2,  // user "reboot" CLI, Reset-Button, sw-reset
  WDT_RESET_WDT      = 3,  // watchdog timeout
  WDT_RESET_PANIC    = 4,  // panic / abort / lockup
  WDT_RESET_BROWNOUT = 5,  // ESP32 only -- NRF52 hat keine Direkt-
                           // entsprechung, wir mappen das auf COLD.
};

// State-Machine fuer WDT-Activation:
enum WdtState : uint8_t {
  WDT_STATE_OFF      = 0,  // Pref off -- niemals aktivieren
  WDT_STATE_PENDING  = 1,  // arm am Ende vom ersten loop()
  WDT_STATE_SKIP_WIN = 2,  // letzter Reset war WDT -- wait 10 min
  WDT_STATE_ACTIVE   = 3,  // aktiv -- pet bei jedem loop()
};

static WdtResetKind _wdt_last_reset    = WDT_RESET_UNKNOWN;
static WdtState     _wdt_state         = WDT_STATE_OFF;
static uint32_t     _wdt_skip_until_ms = 0;

static WdtResetKind wdtMapResetReason() {
#if defined(ESP32)
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return WDT_RESET_COLD;
    case ESP_RST_SW:       return WDT_RESET_WARM;
    case ESP_RST_EXT:      return WDT_RESET_WARM;
    case ESP_RST_PANIC:    return WDT_RESET_PANIC;
    case ESP_RST_INT_WDT:  return WDT_RESET_WDT;
    case ESP_RST_TASK_WDT: return WDT_RESET_WDT;
    case ESP_RST_WDT:      return WDT_RESET_WDT;
    case ESP_RST_BROWNOUT: return WDT_RESET_BROWNOUT;
    default:               return WDT_RESET_UNKNOWN;
  }
#elif defined(NRF52_PLATFORM)
  // 2026-06-15 BUGFIX: NICHT direkt von NRF_POWER->RESETREAS lesen --
  // SoftDevice ist hier (nach board.begin()) schon aktiv, direkter
  // Zugriff = HardFault. Wir lesen den vor SystemInit captured Wert
  // (siehe constructor wdtCaptureResetReason oben) und clearen via
  // SoftDevice-aware Pfad.
  uint32_t r = s_nrf52_resetreas_captured;
  uint8_t sd_enabled = 0;
  sd_softdevice_is_enabled(&sd_enabled);
  if (sd_enabled) {
    sd_power_reset_reason_clr(0xFFFFFFFFUL);
  } else {
    NRF_POWER->RESETREAS = 0xFFFFFFFFUL;
  }
  if (r & POWER_RESETREAS_DOG_Msk)      return WDT_RESET_WDT;
  if (r & POWER_RESETREAS_LOCKUP_Msk)   return WDT_RESET_PANIC;
  if (r & POWER_RESETREAS_SREQ_Msk)     return WDT_RESET_WARM;
  if (r & POWER_RESETREAS_RESETPIN_Msk) return WDT_RESET_WARM;
  return WDT_RESET_COLD;  // OFF / POR / BOR / r==0 -> kalt
#else
  return WDT_RESET_UNKNOWN;
#endif
}

static const char* resetKindStr(WdtResetKind k) {
  switch (k) {
    case WDT_RESET_COLD:     return "COLD";
    case WDT_RESET_WARM:     return "WARM";
    case WDT_RESET_WDT:      return "WDT";
    case WDT_RESET_PANIC:    return "PANIC";
    case WDT_RESET_BROWNOUT: return "BROWNOUT";
    default:                 return "UNKNOWN";
  }
}

static void activateWatchdog() {
#if defined(ESP32)
  // arduino-esp32 hat den TWDT schon initialisiert (5s default fuer IDLE-
  // Tasks). Wir rekonfigurieren auf unser Timeout + adden loopTask.
  // API-Unterschied: ESP-IDF 4.x (espressif32@6.x, arduino-esp32 2.x)
  // bietet nur die alte init(timeout, panic)-Form, IDF 5.x die neue
  // reconfigure(config_t*)-Form.
  #if ESP_IDF_VERSION_MAJOR >= 5
    esp_task_wdt_config_t cfg = {
      .timeout_ms     = (uint32_t)WATCHDOG_TIMEOUT_S * 1000UL,
      .idle_core_mask = 0,
      .trigger_panic  = true,
    };
    esp_task_wdt_reconfigure(&cfg);
  #else
    esp_task_wdt_init(WATCHDOG_TIMEOUT_S, true);
  #endif
  esp_task_wdt_add(NULL);   // loopTask
#endif
#if defined(NRF52_PLATFORM)
  // NRF52 WDT ist NICHT stoppbar einmal gestartet -- nur Reset stoppt ihn.
  // Daher Timeout grosszuegig + PAUSE_SLEEP_HALT-Behavior:
  // pausiert im System-ON-Sleep (Bluefruit/SoftDevice WFE) und im
  // Debugger-HALT -- kein faelschliches Trigger bei legitimen Idle-Phasen.
  // CRV-Register: Zaehler in 32.768kHz-Ticks. 90s * 32768 = 2949120.
  nrf_wdt_behaviour_set(NRF_WDT, NRF_WDT_BEHAVIOUR_PAUSE_SLEEP_HALT);
  nrf_wdt_reload_value_set(NRF_WDT,
      (uint32_t)WATCHDOG_TIMEOUT_S * 32768UL);
  nrf_wdt_reload_request_enable(NRF_WDT, NRF_WDT_RR0);
  nrf_wdt_task_trigger(NRF_WDT, NRF_WDT_TASK_START);
#endif
}

static void petWatchdog() {
#if defined(NRF52_PLATFORM)
  // 2026-06-15 T1000-E Workaround: wenn CLI 'reboot' oder 'dfu' das
  // shouldStopPettingWdt-Flag gesetzt hat, NICHT mehr petten. WDT
  // feuert dann nach <=5s (frisch gestartet via armWdtReset) bzw.
  // <=90s (bestehender App-WDT). Universeller Reset-Mechanismus weil
  // NVIC_SystemReset auf T1000-E nicht zuverlaessig greift.
  if (the_mesh.shouldStopPettingWdt()) return;
#endif
  if (_wdt_state != WDT_STATE_ACTIVE) return;
#if defined(ESP32)
  esp_task_wdt_reset();
#endif
#if defined(NRF52_PLATFORM)
  nrf_wdt_reload_request_set(NRF_WDT, NRF_WDT_RR0);
#endif
}

// Wird am Ende vom loop() aufgerufen -- handle State-Transitions:
//   PENDING  -> ACTIVE  (nach erstem loop())
//   SKIP_WIN -> ACTIVE  (nach 10 min wenn letzter Reset WDT war)
static void maintainWatchdog() {
  if (_wdt_state == WDT_STATE_PENDING) {
    activateWatchdog();
    _wdt_state = WDT_STATE_ACTIVE;
  } else if (_wdt_state == WDT_STATE_SKIP_WIN) {
    // Wraparound-sicher: signed-Diff fuer 'jetzt >= until'
    if ((int32_t)(millis() - _wdt_skip_until_ms) >= 0) {
      activateWatchdog();
      _wdt_state = WDT_STATE_ACTIVE;
    }
  }
}


#if defined(ENABLE_WIFI_INTERFACE) && defined(ENABLE_ESP_MDNS)
#define HAS_ESP_MDNS
#include <ESPmDNS.h>
#endif

// Believe it or not, this std C function is busted on some platforms!
static uint32_t _atoi(const char* sp) {
  uint32_t n = 0;
  while (*sp && *sp >= '0' && *sp <= '9') {
    n *= 10;
    n += (*sp++ - '0');
  }
  return n;
}

// interface manager
#include <helpers/MultiSerialInterface.h>
MultiSerialInterface interface_manager;

// include bluetooth interface
#if defined(BLE_PIN_CODE)
  #ifdef ESP32
    // include esp32 bluetooth interface
    #include <helpers/esp32/SerialBLEInterface.h>
    SerialBLEInterface bluetooth_interface;
  #elif defined(NRF52_PLATFORM)
    // include nrf52 bluetooth interface
    #include <helpers/nrf52/SerialBLEInterface.h>
    SerialBLEInterface bluetooth_interface;
  #elif defined(RP2040_PLATFORM)
    // include rp2040 (Pico W / CYW43) bluetooth interface
    #include <helpers/rp2040/SerialBLEInterface.h>
    SerialBLEInterface bluetooth_interface;
  #else
    #error "SerialBLEInterface is not defined for this platform"
  #endif
#endif

// include wifi interface
#ifdef ENABLE_WIFI_INTERFACE
  #ifndef WIFI_SSID
    #define WIFI_SSID ""
  #endif
  #ifndef WIFI_PWD
    #define WIFI_PWD ""
  #endif
  #ifndef TCP_PORT
    #define TCP_PORT 5000
  #endif
  #ifndef WIFI_RETRY_INTERVAL
    #if defined(RP2040_PLATFORM)
      #define WIFI_RETRY_INTERVAL 30000   // each attempt blocks loop(), so retry less often
    #else
      #define WIFI_RETRY_INTERVAL 10000   // millis between reconnect attempts
    #endif
  #endif
  #ifndef WIFI_RETRY_TIMEOUT
    #define WIFI_RETRY_TIMEOUT 5000     // RP2040: cap on how long one join may block loop()
  #endif
  #if defined(ESP32) || defined(RP2040_PLATFORM)
    #include <helpers/wifi/SerialWifiInterface.h>
    SerialWifiInterface wifi_interface;
  #else
    #error "SerialWifiInterface is not defined for this platform"
  #endif
#endif

// include usb interface
#if defined(ENABLE_USB_INTERFACE)
  #include <helpers/ArduinoSerialInterface.h>
  ArduinoSerialInterface usb_serial_interface;
#endif

// include ethernet interface
#if defined(ETHERNET_ENABLED)
  #include <helpers/ethernet/EthernetInterface.h>
  ETHERNET_CLASS ethernet_interface;
#endif

// include hardware serial interface
#if defined(SERIAL_RX)
  #include <helpers/ArduinoSerialInterface.h>
  ArduinoSerialInterface hardware_serial_interface;
  HardwareSerial companion_serial(1);
#endif

// platform file system
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  #include <InternalFileSystem.h>
  #if defined(QSPIFLASH)
    #include <CustomLFS_QSPIFlash.h>
    DataStore store(InternalFS, QSPIFlash, rtc_clock);
  #else
    #if defined(EXTRAFS)
      #include <CustomLFS.h>
      CustomLFS ExtraFS(0xD4000, 0x19000, 128);
      DataStore store(InternalFS, ExtraFS, rtc_clock);
    #else
      DataStore store(InternalFS, rtc_clock);
    #endif
  #endif
#elif defined(RP2040_PLATFORM)
  #include <LittleFS.h>
  DataStore store(LittleFS, rtc_clock);
#elif defined(ESP32)
  #include <SPIFFS.h>
  DataStore store(SPIFFS, rtc_clock);
#endif

/* GLOBAL OBJECTS */
StdRNG fast_rng;
SimpleMeshTables tables;
MyMesh the_mesh(radio_driver, fast_rng, rtc_clock, tables, store);

/* END GLOBAL OBJECTS */

void halt() {
  while (1) ;
}

/* WIFI RECONNECT TRACKERS */
#ifdef ENABLE_WIFI_INTERFACE
  bool wifi_needs_reconnect = false;
  unsigned long last_wifi_reconnect_attempt = 0;
  char wifi_ssid[33] = WIFI_SSID;   // replaced by stored prefs at boot, if set
  char wifi_pwd[64] = WIFI_PWD;
  bool wifi_was_connected = false;
  bool wifi_enabled = false;   // set at boot from prefs; false also when the effective SSID is blank
#endif

#if defined(DISPLAY_CLASS) && defined(EINK_REFRESH_LOOP)
static void loopDuringDisplayRefresh();
#endif

// DL9SAU 2026-06-16 OTA: Boot-Mode-Flag (RAM-only). Wird in setup()
// gesetzt wenn _prefs.ota_pending != 0 (nur ESP, siehe unten). Dann wird
// BLE-Init geskippt und nach setup() direkt board.startOTAUpdate gerufen.
// NRF52 hat keinen WiFi-OTA-Pfad -- bleibt dort immer false. Deklaration
// bewusst plattform-neutral (2026-08-10 Merge 1.17.0): der BLE-Skip-Guard
// in der gebuendelten Interface-Sektion kompiliert so uniform auf allen
// Plattformen (auf NRF52 ist der Guard transparent, weil immer false).
static bool g_ota_boot_mode = false;

// DL9SAU 2026-06-16 T1000-E Boot-Hang Diagnose:
// LED-Marker VOR Serial.begin() damit wir sehen ob setup() ueberhaupt
// erreicht wird -- USB-CDC kommt manchmal nicht zustande aber LED
// koennen wir auch ohne Host sehen. Plus: Trace-Marker nach jedem
// Setup-Schritt. Build mit -D NRF52_BOOT_TRACE aktivieren.
#if defined(NRF52_PLATFORM) && (defined(NRF52_BOOT_TRACE) || defined(NRF52_BOOT_LED_ONLY))
static void diag_led_pulse(int count) {
  pinMode(LED_PIN, OUTPUT);
#if defined(NRF52_BOOT_LED_ONLY) && !defined(NRF52_BOOT_TRACE)
  // Nur-LED-Diagnose: langsam und deutlich sichtbar (10 s), damit man
  // sehen kann, dass setup() erreicht wurde -- auch ohne Serial.
  for (int i = 0; i < 10; i++) {
    digitalWrite(LED_PIN, HIGH); delay(600);
    digitalWrite(LED_PIN, LOW);  delay(400);
  }
#else
  for (int i = 0; i < count; i++) {
    digitalWrite(LED_PIN, HIGH); delay(80);
    digitalWrite(LED_PIN, LOW);  delay(120);
  }
#endif
}
 #define DIAG_LED(n)  diag_led_pulse(n)
#else
 #define DIAG_LED(n)
#endif
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
static void diag_marker(const char* m) {
  Serial.print("\r\n# [T1000-E diag] ");
  Serial.println(m);
  Serial.flush();
}
 #define DIAG_MARK(s) diag_marker(s)
#else
 #define DIAG_MARK(s)
#endif

void setup() {
  // T1000-E Diag: 3 Blinks VOR Serial.begin. Wenn diese kommen,
  // sind wir im setup() angekommen, C++-Constructors waren ok.
  DIAG_LED(3);
  // DL9SAU 2026-06-16: USB-CDC RX-Buffer hochsetzen BEVOR Serial.begin().
  // Auf ESP32-S3 HWCDC ist setRxBufferSize NACH begin() vielfach
  // unwirksam -- ein nachtraegliches Set-im-backup-restore-Start
  // bringt nichts wenn die Default-Allokation (~256 byte) schon
  // steht. 8 KB sind komfortabel fuer 'backup restore' Pastes mit
  // Multi-Block-Buffer + Parse-Stall (~50 ms) bei USB-Full-Speed.
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
  Serial.setRxBufferSize(8192);
#endif
  Serial.begin(115200);
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
  // 2026-06-16 (User-Wunsch): bis zu 20 s auf USB-CDC-Connect warten,
  // dabei langsamen LED-Heartbeat (1 Hz) damit User sieht 'Geraet
  // wartet, jetzt connecten'. Ohne dieses Warten gingen Trace-Marker
  // verloren bevor das Terminal verbunden war.
  {
    unsigned long t0 = millis();
    pinMode(LED_PIN, OUTPUT);
    while (!Serial && (millis() - t0) < 20000UL) {
      digitalWrite(LED_PIN, HIGH); delay(100);
      digitalWrite(LED_PIN, LOW);  delay(900);
    }
    // Zusaetzlich 500 ms damit Host CDC-Stream-Read bereit hat.
    delay(500);
  }
  // Marker 3x wiederholen damit ein Connect mit kleinem Lag sicher
  // mindestens eine Zeile sieht.
  for (int i = 0; i < 3; i++) {
    DIAG_MARK("M0 serial up");
    delay(300);
  }
#endif
  // 2026-07-05: Reset-Reason FRUEH lesen + an MyMesh weitergeben, damit
  // MyMesh::begin() intern den Boot-Log-Push (vor "booted") mit der
  // richtigen Info generieren kann. wdtMapResetReason() liest hardware
  // register -- sicher hier aufrufbar.
  _wdt_last_reset = wdtMapResetReason();
  the_mesh.setLastResetReason((uint8_t)_wdt_last_reset);
  // DL9SAU 2026-06-01 v2: USB-CDC TX-Timeout sehr klein halten. Verhindert
  // loop()-Stalls wenn das Geraet ohne USB-Host laeuft (z.B. Powerbank) und
  // der TX-FIFO sich fuellt -- ohne diesen Hint koennte Serial.write() bis
  // zu 100 ms blocken (HWCDC-Default), was iOS-BLE-Verbindungen abreissen
  // laesst.
  //
  // ACHTUNG: setTxTimeoutMs(0) NICHT benutzen. Arduino-ESP32 HWCDC.cpp hat
  // einen Underflow-Bug -- die innere 'tries'-Variable (uint32_t) startet
  // bei tx_timeout_ms, wird auf 'kein Progress' dekrementiert, und wrappt
  // zu 0xFFFFFFFF wenn sie bei 0 startet. Die 'tries == 0'-Abbruchbedingung
  // wird dann nie wahr. Folge: Serial.write() blockiert effektiv unendlich
  // wenn HWCDC den Host als 'connected' sieht aber das FIFO nicht drained
  // (Boot ohne USB-Host -> Tracker bleibt an "Loading..." haengen, bis
  // jemand cu / Serial-Console oeffnet). Empirisch nachgewiesen 2026-05-31.
  //
  // Mit einem kleinen aber non-zero Wert wird der Underflow vermieden
  // und Blockzeiten sind unter der BLE-Supervision-Schwelle.
  // 1 ms statt frueher 5 ms (User-Report 2026-06-02): bei Powerbank-Use
  // und vielen kurz aufeinander folgenden Serial.write-Aufrufen (z.B.
  // 'backup save' mit hunderten Lines) summieren sich 5 ms × N zu BLE-
  // Supervision-Reiss-Time. 1 ms × N ist 5x sicherer; zusaetzlich gibt
  // es jetzt 'if (Serial)'-Guards an den heissen Stellen (backupSave,
  // pushDebugLog).
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(1);
#endif

#ifdef ESP32
  // DL9SAU 2026-06-02: ESP_LOG-Flut der Arduino-ESP32-Libraries
  // (insb. BLE-Stack) komplett stillstellen. Beobachtet: bei BLE-
  // disconnect spammed BLECharacteristic::notify() 'rc=-1 Unknown
  // ESP_ERR' im Sekundentakt -- jeder log_e()-Aufruf erzeugt
  // Serial-Output, was bei nicht-drained CDC zu Block-Akkumulation
  // fuehrt. Wir haben unseren eigenen pushDebugLog (gated von
  // log_flags), brauchen die generischen ESP-LIB-Errors nicht im
  // Companion-Channel-Build.
  // Falls jemand fuer ESP-IDF-Debugging die Logs wieder will,
  // diesen Aufruf temporaer auskommentieren.
  esp_log_level_set("*", ESP_LOG_NONE);
#endif

#if defined(ESP32) && !defined(WIFI_SSID)
  // Power down the WiFi side of the radio when only BLE/USB is used.
  // Saves ~10-20 mA on ESP32-S3 idle current.
  WiFi.persistent(false);
  WiFi.mode(WIFI_OFF);
  esp_wifi_stop();
  esp_wifi_deinit();
#endif

  DIAG_MARK("M1 pre board.begin");
  board.begin();
  DIAG_MARK("M2 post board.begin");

#ifdef HAS_EXTERNAL_WATCHDOG
  external_watchdog.begin();
#endif

#ifdef DISPLAY_CLASS
  DisplayDriver* disp = NULL;
  if (display.begin()) {
    disp = &display;
    disp->startFrame();
  #ifdef ST7789
    disp->setTextSize(2);
  #endif
    disp->drawTextCentered(disp->width() / 2, 28, "Loading...");
    disp->endFrame();
  }
#endif

  DIAG_MARK("M3 pre radio_init");
  if (!radio_init()) { halt(); }
  DIAG_MARK("M4 post radio_init");

  fast_rng.begin(radio_driver.getRngSeed());
  DIAG_MARK("M5 post fast_rng.begin");

#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  DIAG_MARK("M6 pre InternalFS.begin");
  InternalFS.begin();
  DIAG_MARK("M7 post InternalFS.begin");
  #if defined(QSPIFLASH)
    DIAG_MARK("M8 pre QSPIFlash.begin");
    if (!QSPIFlash.begin()) {
      // debug output might not be available at this point, might be too early. maybe should fall back to InternalFS here?
      MESH_DEBUG_PRINTLN("CustomLFS_QSPIFlash: failed to initialize");
      DIAG_MARK("M8b QSPIFlash FAILED");
    } else {
      MESH_DEBUG_PRINTLN("CustomLFS_QSPIFlash: initialized successfully");
      DIAG_MARK("M8c QSPIFlash ok");
    }
  #else
  #if defined(EXTRAFS)
      DIAG_MARK("M8 pre ExtraFS.begin");
      ExtraFS.begin();
      DIAG_MARK("M8 post ExtraFS.begin");
      // DL9SAU 2026-07-11: NRF52_FORMAT_EXTRAFS_ONCE (boot-time One-Shot-Format)
      // entfernt -- abgeloest durch den erreichbaren CLI-Befehl 'reformat yes'
      // (formatFileSystem: InternalFS + ExtraFS, + Daten-Rewrite).
  #endif
  #endif
  DIAG_MARK("M9 pre store.begin");
  store.begin();
#if defined(NRF52_PLATFORM) && defined(NRF52_RESCUE_RESET_PREFS)
  // One-shot rescue: corrupt /new_prefs (wrong layout / garbage bytes) makes
  // BLE (bluetooth_active) and CLI (serial_cli_persist_on) appear off.
  // Rename instead of delete: littlefs rename is atomic and the old file
  // survives as evidence. loadPrefs() then finds nothing -> clean defaults.
  {
    const char* names[2] = { "/new_prefs", "/node_prefs" };
    for (int i = 0; i < 2; i++) {
      if (store.fileExists(names[i])) {
        char dst[40];
        snprintf(dst, sizeof(dst), "%s.corrupt", names[i]);
        DIAG_MARK((String("RESCUE: rename ") + names[i] + " -> " + dst).c_str());
        store.renameFile(names[i], dst);
      }
    }
  }
#endif
  // DL9SAU 2026-07-14 (Stufe 2): FRUEHER Shutdown-Check -- nach store.begin
  // (Sentinel-Datei lesbar), VOR the_mesh.begin/BLE/Kontakten. Entscheidet aus
  // dem Hint in /shutdown_pending (kein Prefs-Parse) ob wir aus bleiben (billiger
  // Re-Sleep, kein BLE/Kontakte-Flackern) oder booten. Kehrt nur bei Boot zurueck.
  the_mesh.earlyShutdownCheck();
  DIAG_MARK("M10 pre the_mesh.begin");
  the_mesh.begin(
    #ifdef DISPLAY_CLASS
        disp != NULL
    #else
        false
    #endif
  );

  DIAG_MARK("M11 post the_mesh.begin");
#elif defined(RP2040_PLATFORM)
  LittleFS.begin();
  store.begin();
  the_mesh.begin();
#elif defined(ESP32)
  SPIFFS.begin(true);
  store.begin();
  the_mesh.begin(
    #ifdef DISPLAY_CLASS
        disp != NULL
    #else
        false
    #endif
  );

  // Wunschliste 58 Phase B (2026-06-13): CPU-Clock-Frequenz aus Pref
  // anwenden. Wert 0 = "Default behalten" (auf ESP32-S3 = 240 MHz).
  // Anwendung NACH the_mesh.begin() (Prefs geladen) und VOR
  // serial_interface.begin() / WiFi.begin() (BLE/WiFi-Stack-Init laeuft
  // dann mit neuer Frequenz, Stack-Timing-Kalibrierung stimmt).
  // User-Vergleich LoRa-APRS-Firmware: 80 MHz, 155 mA (kein BLE).
  //
  // SAFETY-FLOOR 80 MHz (User-Lockout 2026-06-14): 'set cpu.clock 40'
  // sah harmlos aus aber das Geraet locked sich mit Boot-Loop (abort()
  // an BLE/Radio-Init waehrend Stack-Initialisierung). User kommt dann
  // nicht mehr an die CLI um zurueckzusetzen. -> Werte < 80 hier
  // ignorieren (Default 240 wird angewendet); Pref bleibt fuer
  // Diagnose im Flash, kann via CLI 'set cpu.clock max' geheilt werden.
  {
    uint8_t cclk = the_mesh.getNodePrefs()->cpu_clock_mhz;
    if (cclk != 0 && cclk >= 80) {
      setCpuFrequencyMhz((uint32_t)cclk);
    }
    // else: Pref ungueltig oder 0 -> Build-Default behalten.
  }

#ifdef ESP_PLATFORM
  // DL9SAU 2026-06-16 OTA Plan A: Pending-Flag aus Prefs lesen.
  // Wenn gesetzt: clear + savePrefs sofort (commit-Clear), damit ein
  // crash im OTA-Mode keinen Endless-OTA-Loop ausloest. Dann RAM-flag
  // setzen und unten BLE-Init skippen.
  if (the_mesh.getNodePrefs()->ota_pending != 0) {
    g_ota_boot_mode = true;
    the_mesh.getNodePrefs()->ota_pending = 0;
    the_mesh.savePrefs();
    Serial.println("\r\n# OTA boot mode -- skipping BLE init.");
  }
#endif
#else
  #error "need to define filesystem"
#endif

  // === Interface-Sektion (Upstream 1.17.0: MultiSerialInterface) ===
  // DL9SAU 2026-08-10 Merge 1.17.0: Upstream buendelt alle Interfaces in
  // interface_manager (mehrere gleichzeitig moeglich, z.B. USB-CLI + BLE-App).
  // Ersetzt das fruehere pro-FS-Zweig serial_interface. Unsere Boot-Anpassungen
  // (OTA-Skip, DIAG-Marker, NRF52-Power-Wake) sind hier eingewoben.

#ifdef BLE_PIN_CODE // 123456 by default
  if (the_mesh.getNodePrefs()->ble_pin == 0) {
#ifdef DISPLAY_CLASS
    if (disp != NULL && BLE_PIN_CODE == 123456) {
      StdRNG rng;
      the_mesh.setBLEPin(rng.nextInt(100000, 999999)); // random pin each session
    } else {
      the_mesh.setBLEPin(BLE_PIN_CODE); // otherwise static pin
    }
#else
    the_mesh.setBLEPin(BLE_PIN_CODE); // otherwise static pin
#endif
  } else {
    the_mesh.setBLEPin(the_mesh.getNodePrefs()->ble_pin);
  }
#else
  the_mesh.setBLEPin(0);
#endif

// add bluetooth interface
#if defined(BLE_PIN_CODE)
  // DL9SAU 2026-06-16 OTA Plan A: BLE-Stack-Init nur wenn KEIN OTA-Boot-Mode
  // (sonst ist der Heap nicht frei fuer WiFi+OTA). g_ota_boot_mode ist auf
  // non-ESP-Plattformen immer false -> Guard ist dort transparent.
  if (!g_ota_boot_mode) {
    DIAG_MARK("M12 pre bluetooth_interface.begin");
    char *prefix = BLE_NAME_PREFIX;
    char *ble_name = the_mesh.getNodePrefs()->node_name;
    if (the_mesh.getNodePrefs()->ble_name[0]) {
      prefix = "";
      ble_name = the_mesh.getNodePrefs()->ble_name;
    }
#if defined(NRF52_PLATFORM) && defined(NRF52_FORCE_DEFAULT_BLE_NAME)
    // Diagnostic: ignore possibly-corrupt prefs ble_name/node_name so the
    // device is visible in the app with a known name. RAM-only override.
    // Validate the WHOLE string (not just first char): corrupt prefs can have
    // printable first bytes followed by garbage/embedded NUL.
    bool name_ok = ble_name[0] != 0;
    for (const char* p = ble_name; *p && name_ok; p++) {
      uint8_t c = (uint8_t)*p;
      if (c < 0x20 || c > 0x7E) name_ok = false;
    }
    if (!name_ok) {
      prefix = BLE_NAME_PREFIX;
      ble_name = (char *)"T1000E-RESCUE";
    }
#endif
    bluetooth_interface.begin((const char *) prefix, ble_name, the_mesh.getBLEPin());
    interface_manager.addInterface(InterfaceType::Bluetooth, &bluetooth_interface);
    DIAG_MARK("M13 post bluetooth_interface.begin");
  }
#endif

// add wifi interface
#ifdef ENABLE_WIFI_INTERFACE
  // use wifi ssid and password from prefs if ssid is not empty, otherwise use the build flag defaults
  if (the_mesh.getNodePrefs()->wifi_ssid[0]) {
    strcpy(wifi_ssid, the_mesh.getNodePrefs()->wifi_ssid);
    strcpy(wifi_pwd, the_mesh.getNodePrefs()->wifi_pwd);
  }
  // only start wifi if enabled and ssid is not empty
  wifi_enabled = the_mesh.getNodePrefs()->wifi_enabled;
  if (wifi_enabled && wifi_ssid[0]) {
#if defined(ESP32)
    board.setInhibitSleep(true);   // prevent sleep when WiFi is active
    WiFi.setAutoReconnect(true);

    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info){
        if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
            WIFI_DEBUG_PRINTLN("WiFi disconnected (reason=%s). Flagging for reconnect...",
              WiFi.disconnectReasonName((wifi_err_reason_t)info.wifi_sta_disconnected.reason));
            wifi_needs_reconnect = true;
        } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
            WIFI_DEBUG_PRINTLN("WiFi connected successfully!");
            wifi_needs_reconnect = false;
        }
    });
#endif

    WIFI_DEBUG_PRINTLN("connecting to %s", wifi_ssid);

#if defined(RP2040_PLATFORM)
    // the join itself blocks inside the core (CYW43::begin busy-waits for the
    // association), so every attempt stalls the mesh loop. beginNoBlock() only skips the
    // extra DHCP wait. Give the first connect a full window, then bound the retries below.
    WiFi.beginNoBlock(wifi_ssid, wifi_pwd);
    last_wifi_reconnect_attempt = millis();   // let DHCP finish before the poll can retry
#else
    WiFi.begin(wifi_ssid, wifi_pwd);
#endif
    wifi_interface.begin(TCP_PORT);
    interface_manager.addInterface(InterfaceType::WiFi, &wifi_interface);
  } else {
    WIFI_DEBUG_PRINTLN("wifi disabled");
  }
#endif

// add usb interface
#if defined(ENABLE_USB_INTERFACE)
  usb_serial_interface.begin(Serial);
  interface_manager.addInterface(InterfaceType::USB, &usb_serial_interface);
#endif

// add ethernet interface
#if defined(ETHERNET_ENABLED)
  ethernet_interface.begin();
  interface_manager.addInterface(InterfaceType::Ethernet, &ethernet_interface);
#endif

#ifdef HAS_ESP_MDNS
  const char* nodeName = the_mesh.getNodeName();

  // "meshcore_" prefix + sanitized node name, capped at 63 chars (max DNS label length)
  char mdnsName[64];
  const size_t prefixLen = snprintf(mdnsName, sizeof(mdnsName), "meshcore_");
  size_t pos = prefixLen;
  for (size_t i = 0; nodeName[i] != '\0' && pos < sizeof(mdnsName) - 1; ++i) {
    const char c = nodeName[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_') {
      mdnsName[pos++] = c;
    }
  }
  mdnsName[pos] = '\0';

  if (!MDNS.begin(mdnsName)) {
    WIFI_DEBUG_PRINTLN("mDNS failed to start!");
  } else {
    MDNS.addService("meshcore", "tcp", TCP_PORT);
    MDNS.addServiceTxt("meshcore", "tcp", "node-name", nodeName);
    MDNS.addServiceTxt("meshcore", "tcp", "firmware-version", FIRMWARE_VERSION);
    char protocol[12];
    snprintf(protocol, sizeof(protocol), "%d", (int)FIRMWARE_VER_CODE);
    MDNS.addServiceTxt("meshcore", "tcp", "protocol-version", (const char*)protocol);
    MDNS.addServiceTxt("meshcore", "tcp", "build-date", __DATE__);
    MDNS.addServiceTxt("meshcore", "tcp", "build-time", __TIME__);
  }
#endif

// add hardware serial interface
#if defined(SERIAL_RX)
  companion_serial.setPins(SERIAL_RX, SERIAL_TX);
  companion_serial.begin(115200);
  hardware_serial_interface.begin(companion_serial);
  interface_manager.addInterface(InterfaceType::HardwareSerial, &hardware_serial_interface);
#endif

  DIAG_MARK("M14 pre the_mesh.startInterface");
  the_mesh.startInterface(interface_manager);
  DIAG_MARK("M15 post the_mesh.startInterface");
  DIAG_MARK("M16 pre configureBatteryWake");

  // DL9SAU 2026-08-14 (USB-CDC Zwei-Leser-Konflikt, Stufe 1): startInterface()
  // -> interface_manager.enable() enabled ALLE Sub-Interfaces, also auch den
  // USB-Companion-Leser (usb_serial_interface -- ArduinoSerialInterface mit
  // '<'/'>'-Framing auf Serial, NICHT der physische Port). Auf BLE/WiFi-Builds
  // laeuft die App aber ueber BLE/TCP; der USB-CDC ist UNSERE Text-CLI
  // (serialCliLoop liest Serial direkt). Beide wuerden sich sonst um dieselben
  // Serial-Bytes pruegeln -- und usb_serial::isConnected() ist hardcoded true
  // -> Phantom-Verbindung -> unterdrueckt Sleep (Energie). Darum den Companion-
  // LESER hier per Default wieder ausschalten (nur den Leser -- roher USB-Port +
  // Text-CLI bleiben voll da). Der Manager ueberspringt disabled Sub-Interfaces
  // in checkRecvFrame/writeFrame/isConnected. = exakt das saubere v1.16.3-Modell
  // (Companion=BLE, CLI=USB getrennt). Stufe 2 schaltet ihn bei erkanntem
  // '<'-Frame automatisch wieder an. Reine USB-Builds (keine BLE/WiFi-App-
  // Schiene) NICHT anfassen -- dort ist der USB-Companion der einzige App-Pfad
  // und der cli_on-Gate in loop() regelt die Koexistenz.
#if defined(ENABLE_USB_INTERFACE) && (defined(BLE_PIN_CODE) || defined(WIFI_SSID))
  usb_serial_interface.disable();
#endif

#if defined(NRF52_PLATFORM)
  // DL9SAU 2026-07-12 (Power Weg A): HW-Comparator (LPCOMP+VBUS) armieren --
  // NACH bluetooth_interface.begin (SoftDevice UP), damit configureVoltageWake
  // den SD-Pfad nutzt und KEIN Pre-SD-Register-Konflikt entsteht. Vor
  // applyShutdownPendingCheck, damit der Wake vor einem evtl. Re-Sleep armiert
  // ist. No-op ohne NRF52_POWER_MANAGEMENT / chemistry=none.
  the_mesh.configureBatteryWake();
  DIAG_MARK("M16b post configureBatteryWake");
  // DL9SAU 2026-06-20: shutdown_pending-Check NACH BLE-Init -- Bluefruit aktiv
  // = SoftDevice up = USB-PHY hat VBUS-Detect enabled (isExternalPowered()
  // stable). board.powerOff() -> sd_power_system_off() ist jetzt funktional
  // (vorher kein SD -> Error-Return -> Pref wurde irrtuemlich gecleart).
  DIAG_MARK("M17 pre applyShutdownPendingCheck");
  the_mesh.applyShutdownPendingCheck();
  DIAG_MARK("M18 post applyShutdownPendingCheck");
#endif

  DIAG_MARK("M19 pre sensors.begin");
  sensors.begin();
  DIAG_MARK("M20 post sensors.begin");

  // 2026-07-05: Reset-Reason wurde jetzt ganz vorne (nach Serial.begin)
  // gelesen; bootLogAppend() ruft MyMesh::begin() intern auf, VOR dem
  // "booted"-Push. Aufruf hier entfaellt komplett.

#if ENV_INCLUDE_GPS == 1
  // TODO(DL9SAU/T1000-E 1.19.0, M20->M21 Boot-Hang): applyGpsPrefs() haengt beim
  // Boot (BOOT-DIAG: stoppt nach M20). State-Change-Guard in CommonGpsPrefs::apply()
  // reicht allein NICHT. Verdacht: Airoha/MicroNMEA-Apply-Pfad, z.B.
  // AirohaGpsDriver::stop()/enterBackupSleep() -> NmeaGpsDriver::drain()
  // (while(available)>0 read() OHNE Timeout/Limit) und/oder Boot-Doppelinit
  // durch T1000SensorManager::begin() + setGpsOn(). Workaround: Boot-Apply
  // ueberspringen; GPS on/off per CLI funktioniert (1.17.1-Verhalten).
  // the_mesh.applyGpsPrefs();
  (void)0;
#endif

#if defined(NRF52_PLATFORM) && defined(NRF52_FORCE_DEFAULT_BLE_NAME)
  // Diagnostic (RAM-only): corrupt prefs can leave enable-flags at 0:
  //   bluetooth_active        == 0 -> manageBlePower() disables BLE on the
  //                                  first loop() tick after startInterface()
  //   serial_cli_persist_on   == 0 -> serialCliLoop() returns immediately,
  //                                  so USB console looks dead (no prompt).
  // Force both on for this rescue build so the device is reachable.
  the_mesh.getNodePrefs()->bluetooth_active      = 0x20;  // always-on bit
  the_mesh.getNodePrefs()->serial_cli_persist_on = 1;
#endif

#ifdef DISPLAY_CLASS
  DIAG_MARK("M21 pre ui_task.begin");
  ui_task.begin(disp, &sensors, the_mesh.getNodePrefs(), &interface_manager, &the_mesh, the_mesh.getBLEPin(), FIRMWARE_VERSION, FIRMWARE_BUILD_DATE);
  the_mesh.setUI(&ui_task);   // DL9SAU: direkte UI-Callbacks (Buzzer/Shutdown/Display)
  the_mesh.setListener(&ui_task);
#ifdef EINK_REFRESH_LOOP
  if (disp != NULL) disp->setBusyHook(loopDuringDisplayRefresh);
#endif
  DIAG_MARK("M22 post ui_task.begin");
#endif

  DIAG_MARK("M23 pre board.onBootComplete");
  board.onBootComplete();
  DIAG_MARK("M24 post board.onBootComplete");

#ifdef ESP_PLATFORM
  // DL9SAU 2026-06-16 OTA Plan A: Im OTA-Boot-Mode direkt nach
  // setup-Abschluss den AsyncWebServer + ElegantOTA starten.
  // Heap ist jetzt frei (kein BLE-Init), 5-min Timeout, auto-Reboot.
  if (g_ota_boot_mode) {
    // 2026-06-16 (Wunschliste 72): passwd_admin -> HTTP-Basic-Auth.
    // Wenn pref leer ist, bleibt OTA offen.
    board.setOTAAuth("admin", the_mesh.getNodePrefs()->passwd_admin);
    char r[160];
    board.startOTAUpdate(the_mesh.getNodePrefs()->node_name, r);
    Serial.print("\r\n# ");
    Serial.println(r);
  }
#endif

  // Wunschliste 53 (2026-06-14): Boot-Log wurde nach 2026-07-05 nach oben
  // (VOR applyGpsPrefs/UI/onBootComplete) verschoben. Aufruf hier
  // entfaellt.
  // WDT-State initialisieren (kein activate hier -- erst am Ende vom
  // ersten loop(), damit BLE/LoRa-/Sensor-Init mit ihren langlaufenden
  // Stack-Inits den Pet-Cycle nicht verzoegern).
  if (the_mesh.getNodePrefs()->watchdog_mode == 1) {
    if (_wdt_last_reset == WDT_RESET_WDT) {
      // Letzter Reset war WDT-Trigger -- 10 min Skip-Window, dann scharf.
      _wdt_state         = WDT_STATE_SKIP_WIN;
      _wdt_skip_until_ms = millis() + WATCHDOG_SKIP_WIN_MS;
    } else {
      _wdt_state = WDT_STATE_PENDING;
    }
  }
}

// Work that must keep running even while the UI is blocked (e.g. by an e-ink refresh).
// Called from loop() and from the display busy hook, so both always run the same set.
static void loopCore() {
  the_mesh.loop();
  interface_manager.loop();
  sensors.loop();
}

#if defined(DISPLAY_CLASS) && defined(EINK_REFRESH_LOOP)
// Runs from inside the e-ink busy wait, so radio/BLE/sensors keep going during a panel refresh.
// Must not touch the display: UI listener callbacks only update state and schedule the next frame.
static void loopDuringDisplayRefresh() {
  static bool active = false;
  if (active) return;
  active = true;
  loopCore();
  active = false;
}
#endif

void loop() {
#if defined(NRF52_PLATFORM) && defined(NRF52_BOOT_TRACE)
  static bool _m25_once = false;
  if (!_m25_once) { _m25_once = true; DIAG_MARK("M25 first loop entry"); }
#endif
  petWatchdog();   // No-op wenn nicht ACTIVE
#ifdef ESP_PLATFORM
  // DL9SAU 2026-06-16 OTA Plan A: im OTA-Boot-Mode KEIN the_mesh.loop()
  // (sonst checkSerialInterface() crasht auf _serial=NULL). Auch
  // sensors/ui sind irrelevant -- nur tickOTA fuer Timeout + Watchdog
  // bedienen.
  if (g_ota_boot_mode) {
    board.tickOTA();
    maintainWatchdog();
    delay(10);
    return;
  }
#endif
  loopCore();
#ifdef DISPLAY_CLASS
  ui_task.loop();
#endif
  rtc_clock.tick();
  board.loop();
#ifdef HAS_EXTERNAL_WATCHDOG
  external_watchdog.loop();
#endif
  board.tickOTA();   // DL9SAU 2026-06-16: WiFi-OTA 5-min-Timeout check
  maintainWatchdog();   // PENDING -> ACTIVE (nach 1. loop), SKIP -> ACTIVE
  delay(1);   // yield to FreeRTOS idle task; lets ESP32 idle-tick run (and, if
              // esp_pm light sleep is ever enabled, lets the CPU actually sleep)

  if (!the_mesh.hasPendingWork()) {
#if defined(NRF52_PLATFORM)
    board.sleep(0); // nrf ignores seconds param, sleeps whenever possible
#endif
    // Wunschliste 86 Phase 1 -- ESP32 light-sleep REVERTIERT
    // 2026-06-19 (User-Befund: USB-CDC kommt nicht wieder, Button
    // weckt nicht, Display bleibt schwarz nach Logo). Naechster
    // Versuch braucht zwingend Button-GPIO als Wake-Source
    // (PIN_USER_BTN=0 fuer Heltec WT) plus moeglicherweise USB-CDC-
    // Wake. Siehe Wunschliste 86 mit Update-Eintrag.
  }

#ifdef ENABLE_WIFI_INTERFACE
  if (wifi_enabled) {
    // RP2040 has no WiFi event callbacks, so poll the link state instead
  #if defined(RP2040_PLATFORM)
      wifi_needs_reconnect = (WiFi.status() != WL_CONNECTED);
      if (wifi_was_connected == wifi_needs_reconnect) {   // link state changed
        wifi_was_connected = !wifi_needs_reconnect;
        if (wifi_was_connected) {
          WIFI_DEBUG_PRINTLN("connected, listening on %s:%d", WiFi.localIP().toString().c_str(), TCP_PORT);
        } else {
          WIFI_DEBUG_PRINTLN("link lost");
        }
      }
  #endif

    // Safely attempt to reconnect if flagged. On RP2040 each attempt blocks the mesh loop
    // for up to WIFI_RETRY_TIMEOUT, so retry less often and cap how long a join may stall.
    if (wifi_needs_reconnect && (millis() - last_wifi_reconnect_attempt > WIFI_RETRY_INTERVAL)) {
      WIFI_DEBUG_PRINTLN("Attempting manual WiFi reconnect to %s (status %d)...", wifi_ssid, WiFi.status());
    #if defined(RP2040_PLATFORM)
        WiFi.setTimeout(WIFI_RETRY_TIMEOUT);
        WiFi.beginNoBlock(wifi_ssid, wifi_pwd);   // no reconnect() on this platform
    #else
        WiFi.disconnect();
        WiFi.reconnect();
    #endif
      last_wifi_reconnect_attempt = millis();
    }
  }
#endif
}
