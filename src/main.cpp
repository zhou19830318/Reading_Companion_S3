#include <Arduino.h>
#include <BoardFeatures.h>
#include <CloudConfig.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalEnvSensor.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltGesture.h>
#include <I18n.h>
#include <Logging.h>
#include <ReadingAggregate.h>
#include <ReadingSessionFormat.h>
#include <SPI.h>
#include <TwinClient.h>
#include <TwinService.h>
#if BOARD_HAS_SPEAKER
#include <TtsPlayer.h>
#endif
#include <WiFi.h>
#include <WifiIdleManager.h>
#include <builtinFonts/all.h>
#include <esp32-hal-psram.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <sys/time.h>
#include <time.h>

#include <cstdio>
#include <cstring>
#include <new>

#include "CjkUiFontSystem.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "HardwareSelfTest.h"
#include "wakeword/WakeWordDetector.h"
#if defined(ONEPAGE_C61)
#include "bluetooth/BleHidHost.h"
#endif
#include "KOReaderCredentialStore.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "PreIndexer.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SyncClient.h"
#include "SyncOutbox.h"
#include "SyncRunner.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "images/LoadingIcon.h"
#include "pomodoro/PomodoroAlertActivity.h"
#include "pomodoro/PomodoroSession.h"
#include "util/ButtonNavigator.h"
#include "util/ScreenshotUtil.h"
#include "util/UiSound.h"

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts());
static unsigned long allowSleepAt = 0;

// ── digital-twin control plane (v2 /api/v1/twin/stream) ────────────────
// The host-testable Service owns the protocol/executor/state machine; the
// device-only Client owns the WebSocket transport. Both run on the main loop
// only. The control connection is only ever opened while Wi-Fi is already up —
// it never powers the radio on for its own sake.
// The Service is ~39 KB (state scratch, 12 KB state frame buffer, executor
// command cache). Keeping it as a global .bss object cost a fifth of the
// internal heap on S3 and made opening an EPUB panic in esp_phy; it is only
// touched from the main loop, so it belongs in PSRAM.
static DeviceTwin::Service* twinService = nullptr;
DeviceTwin::Client twinClient;
static char twinBootId[DeviceTwin::Limit::kBootId + 1] = {};
static bool twinConfigured = false;
// Local ESP-SR wake-word detector (S3 only). Armed with the same relay config
// as the twin control plane; polled from the main loop while no capture owns
// the microphone or the loop.
static bool wakeWordEnabled = false;

static void reconfigureWakeWord(bool haveRelay) {
  if (!haveRelay) {
    if (wakeWordEnabled) {
      WakeWordDetector::getInstance().end();
      wakeWordEnabled = false;
      LOG_INF("WAKE", "local wake word disabled");
    }
    return;
  }
  if (!wakeWordEnabled) {
    wakeWordEnabled = WakeWordDetector::getInstance().begin();
    LOG_INF("WAKE", "local wake word %s", wakeWordEnabled ? "enabled" : "unavailable");
  }
}
// State/executor pump cadence. The socket is driven every loop pass, but the
// (SD-reading) state collector and command machine run at a modest interval.
static constexpr unsigned long TWIN_POLL_MS = 200;
static unsigned long lastTwinPollMs = 0;

static DeviceTwin::Service* ensureTwinService() {
  if (twinService != nullptr) return twinService;
  void* mem = heap_caps_malloc(sizeof(DeviceTwin::Service), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  const bool psram = mem != nullptr;
  if (mem == nullptr) {
    mem = heap_caps_malloc(sizeof(DeviceTwin::Service), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }
  if (mem == nullptr) {
    LOG_ERR("TWN", "OOM: twin service (%u bytes)", static_cast<unsigned>(sizeof(DeviceTwin::Service)));
    return nullptr;
  }
  twinService = new (mem) DeviceTwin::Service();
  LOG_INF("TWN", "service allocated in %s (%u bytes)", psram ? "PSRAM" : "internal heap",
          static_cast<unsigned>(sizeof(DeviceTwin::Service)));
  return twinService;
}

static void generateTwinBootId() {
  if (twinBootId[0] != '\0') return;
  const uint32_t r0 = esp_random(), r1 = esp_random(), r2 = esp_random(), r3 = esp_random();
  snprintf(twinBootId, sizeof(twinBootId), "%08lx%08lx%08lx%08lx", static_cast<unsigned long>(r0),
           static_cast<unsigned long>(r1), static_cast<unsigned long>(r2), static_cast<unsigned long>(r3));
}

// Re-read the relay config and (re)arm the twin control connection. Called at
// boot, after serial RELAY/DEVICEID saves, and after a web /api/cloud save.
// Idempotent: Client::configure() keeps a live socket when the values are
// unchanged, and Service::configure() only runs when the config actually arms.
void reconfigureTwin() {
  CLOUD_CFG.load();
  const bool have = SETTINGS.voiceRelayEnabled != 0 && CLOUD_CFG.relayUrl[0] != '\0' &&
                    CLOUD_CFG.relayToken[0] != '\0' && CLOUD_CFG.relayDeviceId[0] != '\0';
  reconfigureWakeWord(have);
  if (!have) {
    if (twinConfigured) {
      twinClient.clearConfig();
      twinConfigured = false;
      LOG_INF("TWN", "control plane disabled (relay not configured)");
    }
    return;
  }

  DeviceTwin::Service* service = ensureTwinService();
  if (service == nullptr) {
    twinConfigured = false;
    return;
  }
  generateTwinBootId();
  twinClient.setService(service);
  if (twinClient.configure(CLOUD_CFG.relayUrl, CLOUD_CFG.relayToken, CLOUD_CFG.relayDeviceId)) {
    service->configure(CLOUD_CFG.relayDeviceId, twinBootId, &twinClient, &activityManager);
    twinConfigured = true;
  } else {
    twinConfigured = false;
  }
}

// Fonts
EpdFont notoserif14RegularFont(&notoserif_14_regular);
EpdFont notoserif14BoldFont(&notoserif_14_bold);
EpdFont notoserif14ItalicFont(&notoserif_14_italic);
EpdFont notoserif14BoldItalicFont(&notoserif_14_bolditalic);
EpdFontFamily notoserif14FontFamily(&notoserif14RegularFont, &notoserif14BoldFont, &notoserif14ItalicFont,
                                    &notoserif14BoldItalicFont);
#ifndef OMIT_FONTS
EpdFont notoserif12RegularFont(&notoserif_12_regular);
EpdFont notoserif12BoldFont(&notoserif_12_bold);
EpdFont notoserif12ItalicFont(&notoserif_12_italic);
EpdFont notoserif12BoldItalicFont(&notoserif_12_bolditalic);
EpdFontFamily notoserif12FontFamily(&notoserif12RegularFont, &notoserif12BoldFont, &notoserif12ItalicFont,
                                    &notoserif12BoldItalicFont);
EpdFont notoserif16RegularFont(&notoserif_16_regular);
EpdFont notoserif16BoldFont(&notoserif_16_bold);
EpdFont notoserif16ItalicFont(&notoserif_16_italic);
EpdFont notoserif16BoldItalicFont(&notoserif_16_bolditalic);
EpdFontFamily notoserif16FontFamily(&notoserif16RegularFont, &notoserif16BoldFont, &notoserif16ItalicFont,
                                    &notoserif16BoldItalicFont);
EpdFont notoserif18RegularFont(&notoserif_18_regular);
EpdFont notoserif18BoldFont(&notoserif_18_bold);
EpdFont notoserif18ItalicFont(&notoserif_18_italic);
EpdFont notoserif18BoldItalicFont(&notoserif_18_bolditalic);
EpdFontFamily notoserif18FontFamily(&notoserif18RegularFont, &notoserif18BoldFont, &notoserif18ItalicFont,
                                    &notoserif18BoldItalicFont);

EpdFont notosans12RegularFont(&notosans_12_regular);
EpdFont notosans12BoldFont(&notosans_12_bold);
EpdFont notosans12ItalicFont(&notosans_12_italic);
EpdFont notosans12BoldItalicFont(&notosans_12_bolditalic);
EpdFontFamily notosans12FontFamily(&notosans12RegularFont, &notosans12BoldFont, &notosans12ItalicFont,
                                   &notosans12BoldItalicFont);
EpdFont notosans14RegularFont(&notosans_14_regular);
EpdFont notosans14BoldFont(&notosans_14_bold);
EpdFont notosans14ItalicFont(&notosans_14_italic);
EpdFont notosans14BoldItalicFont(&notosans_14_bolditalic);
EpdFontFamily notosans14FontFamily(&notosans14RegularFont, &notosans14BoldFont, &notosans14ItalicFont,
                                   &notosans14BoldItalicFont);
EpdFont notosans16RegularFont(&notosans_16_regular);
EpdFont notosans16BoldFont(&notosans_16_bold);
EpdFont notosans16ItalicFont(&notosans_16_italic);
EpdFont notosans16BoldItalicFont(&notosans_16_bolditalic);
EpdFontFamily notosans16FontFamily(&notosans16RegularFont, &notosans16BoldFont, &notosans16ItalicFont,
                                   &notosans16BoldItalicFont);
EpdFont notosans18RegularFont(&notosans_18_regular);
EpdFont notosans18BoldFont(&notosans_18_bold);
EpdFont notosans18ItalicFont(&notosans_18_italic);
EpdFont notosans18BoldItalicFont(&notosans_18_bolditalic);
EpdFontFamily notosans18FontFamily(&notosans18RegularFont, &notosans18BoldFont, &notosans18ItalicFont,
                                   &notosans18BoldItalicFont);

#endif  // OMIT_FONTS

EpdFont smallFont(&notosans_8_regular);
EpdFontFamily smallFontFamily(&smallFont);

// Phonetic fallback face (ASCII + IPA only). Word/review cards draw 【音标】
// content with this font so the stock reader faces can stay cache-compatible.
EpdFont ipa14RegularFont(&notosans_ipa_14_regular);
EpdFontFamily ipa14FontFamily(&ipa14RegularFont);

EpdFont ui10RegularFont(&ubuntu_10_regular);
EpdFont ui10BoldFont(&ubuntu_10_bold);
EpdFontFamily ui10FontFamily(&ui10RegularFont, &ui10BoldFont);

EpdFont ui12RegularFont(&ubuntu_12_regular);
EpdFont ui12BoldFont(&ubuntu_12_bold);
EpdFontFamily ui12FontFamily(&ui12RegularFont, &ui12BoldFont);

// measurement of power button press duration calibration value
unsigned long t1 = 0;
unsigned long t2 = 0;

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,       // cold boot, flash, panic, or plain reboot
  Silent,       // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  QuickResume,  // wake from a quick-resume deep sleep (SD flag; survives power loss)
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;

void silentRestart() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  silentRebootTarget = SILENT_REBOOT_TARGET_HOME;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Silent restart (target=home)");
  // E-ink retains the previous frame until Home's first paint lands (~2-3s).
  // Without an overlay, users don't see the reboot and fire input through to
  // Home. Select on the default selectorIndex=0 then opens the most-recent
  // book, looking like a trampoline back to the reader they just exited.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToReader() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  silentRebootTarget = SILENT_REBOOT_TARGET_READER;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Silent restart (target=reader)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

// Verify power button press duration on wake-up from deep sleep
// Pre-condition: isWakeupByPowerButton() == true
void verifyPowerButtonDuration() {
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP) {
    // Fast path for short press
    // Needed because inputManager.isPressed() may take up to ~500ms to return the correct state
    return;
  }

  // Give the user up to 1000ms to start holding the power button, and must hold for SETTINGS.getPowerButtonDuration()
  const auto start = millis();
  bool abort = false;
  // Subtract the current time, because inputManager only starts counting the HeldTime from the first update()
  // This way, we remove the time we already took to reach here from the duration,
  // assuming the button was held until now from millis()==0 (i.e. device start time).
  const uint16_t calibration = start;
  const uint16_t calibratedPressDuration =
      (calibration < SETTINGS.getPowerButtonDuration()) ? SETTINGS.getPowerButtonDuration() - calibration : 1;

  gpio.update();
  // Needed because inputManager.isPressed() may take up to ~500ms to return the correct state
  while (!gpio.isPressed(HalGPIO::BTN_POWER) && millis() - start < 1000) {
    delay(10);  // only wait 10ms each iteration to not delay too much in case of short configured duration.
    gpio.update();
  }

  t2 = millis();
  if (gpio.isPressed(HalGPIO::BTN_POWER)) {
    do {
      delay(10);
      gpio.update();
    } while (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() < calibratedPressDuration);
    abort = gpio.getPowerButtonHeldTime() < calibratedPressDuration;
  } else {
    abort = true;
  }

  if (abort) {
    // Button released too early. Returning to sleep.
    // IMPORTANT: Re-arm the wakeup trigger before sleeping again
    powerManager.startDeepSleep(gpio);
  }
}
void waitForPowerRelease() {
  gpio.update();
  while (gpio.isPressed(HalGPIO::BTN_POWER)) {
    delay(50);
    gpio.update();
  }
}

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";

static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());
  file.close();
}

static bool loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);
  file.close();
  if (bytesRead != bufferSize) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);
  return true;
}

// Enter deep sleep mode
void enterDeepSleep(bool fromTimeout = false) {
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();

  const bool isQuickResumeSleep =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);
  APP_STATE.showBootScreen = !isQuickResumeSleep;

  APP_STATE.saveToFile();

  // Commit to sleeping before goToSleep() runs the outgoing activity's onExit():
  // a WiFi activity would otherwise silentRestart() here and reboot instead.
  deepSleepInProgress = true;
  activityManager.goToSleep(fromTimeout);

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  }

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

#if defined(ONEPAGE_C61)
  // Tear down BLE before sleep so the BT power domain is released (and the
  // controller isn't left running against a cut power rail on wake).
  if (BLE_HID_HOST.isStarted()) {
    BLE_HID_HOST.stop();
  }
#endif

  // Audio: amp ground off and the I2S channel released before the power rails
  // are cut, or Q2 keeps the MAX98357A alive through sleep.
  UiSound::shutdown();

#if BOARD_HAS_TILT
  TILT.deepSleep();
#endif
  display.deepSleep();
  LOG_DBG("MAIN", "Entering deep sleep");

  powerManager.startDeepSleep(gpio);
}

void setupDisplayAndFonts(bool seamless = false) {
  display.begin(seamless);
  renderer.begin();
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  renderer.insertFont(NOTOSERIF_14_FONT_ID, notoserif14FontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(NOTOSERIF_12_FONT_ID, notoserif12FontFamily);
  renderer.insertFont(NOTOSERIF_16_FONT_ID, notoserif16FontFamily);
  renderer.insertFont(NOTOSERIF_18_FONT_ID, notoserif18FontFamily);

  renderer.insertFont(NOTOSANS_12_FONT_ID, notosans12FontFamily);
  renderer.insertFont(NOTOSANS_14_FONT_ID, notosans14FontFamily);
  renderer.insertFont(NOTOSANS_16_FONT_ID, notosans16FontFamily);
  renderer.insertFont(NOTOSANS_18_FONT_ID, notosans18FontFamily);
#endif  // OMIT_FONTS
  renderer.insertFont(UI_10_FONT_ID, ui10FontFamily);
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);
  renderer.insertFont(NOTOSANS_IPA_14_FONT_ID, ipa14FontFamily);

  // Discover and load SD card fonts
  sdFontSystem.begin(renderer);

#if defined(ONEPAGE_C61) || defined(ONEPAGE_S3)
  // Load the CJK UI font from SD and wire it as a glyph-miss fallback into the
  // builtin UI fonts, so Chinese UI labels — and the "简体中文"/"繁體中文" entries
  // in the language picker — render even before Chinese is selected. Absent
  // font file degrades gracefully (CJK shows as replacement boxes).
  if (cjkUiFontSystem.loadIfAvailable()) {
    cjkUiFontSystem.attachToUiFonts(ui10RegularFont, ui10BoldFont, ui12RegularFont, ui12BoldFont, smallFont);
    // The reader stock fonts render CJK text through the same builtin faces,
    // so they need the fallback too. notoserif16* lives inside OMIT_FONTS;
    // serif14 always exists.
    cjkUiFontSystem.attachTo(notoserif14RegularFont);
#ifndef OMIT_FONTS
    cjkUiFontSystem.attachTo(notoserif16RegularFont);
#endif
  }
#endif

  LOG_DBG("MAIN", "Fonts setup");
}

// VOICE_RX binary upload path. HWCDC's RX FIFO is only 512 B and the main loop
// drains once per iteration, so reading there caps intake at ~20 KB/s and any
// faster host write overruns the FIFO (overflow bytes are lost: observed as
// expect stuck with avail=0). This task reads the CDC endpoint continuously
// into a ring; a full ring makes it stop reading so the endpoint NAKs and the
// host kernel buffers the rest instead of losing it. Only this task touches
// logSerial RX while voiceRxExpect > 0; the loop's line parser stays gated
// until the ring is empty again, so VOICE_RX_END is never eaten as audio.
static constexpr size_t kVRXRingSize = 16384;  // power of two; indexed with &
// Debug-only RX staging ring, kept in PSRAM: the 16 KB .bss array came out of
// the internal heap that Wi-Fi/ESP-SR/EPUB layout need.
static uint8_t* vrxRing = nullptr;
static volatile size_t vrxHead = 0;
static volatile size_t vrxTail = 0;
static volatile size_t voiceRxExpect = 0;
static volatile unsigned long voiceRxLastMs = 0;
static volatile bool vrxDrainBusy = false;

// Buffered upload (CMD:VOICE_RX_BUF): the streaming path above is paced by the
// main loop, so a 17 s clip takes minutes to enter and the relay's ASR sees a
// time-stretched stream (observed: ASR_NO_SPEECH after a full upload). Buffer
// the whole burst in PSRAM at USB speed, then replay it at the 40 ms frame
// cadence the microphone would produce, so the relay sees a normal real-time
// capture. Debug-only: no microphone, no speaker.
static uint8_t* vrxBuf = nullptr;
static size_t vrxBufBytes = 0;
static volatile size_t vrxBufPos = 0;
static volatile bool vrxBufReady = false;
static bool vrxReplayActive = false;
static size_t vrxReplayPos = 0;
static uint32_t vrxReplayNextMs = 0;
static uint32_t vrxReplayStartMs = 0;
// Buffered upload is read by the main loop straight from the CDC ring: the
// drain task exists to keep the 512-byte HWCDC FIFO empty for the paced
// streaming path, but at USB bulk rate its scheduling round-trip is the
// bottleneck, and a full HWCDC ring silently drops bytes. 4 KB per 10 ms loop
// tick is ~400 KB/s, comfortably above the 32 KB/s the clip represents.
static volatile size_t vrxDirectRemaining = 0;
static volatile unsigned long vrxDirectLastMs = 0;

static void vrxBufferedReset() {
  if (vrxBuf != nullptr) {
    heap_caps_free(vrxBuf);
    vrxBuf = nullptr;
  }
  vrxBufBytes = 0;
  vrxBufPos = 0;
  vrxBufReady = false;
  vrxReplayActive = false;
  vrxReplayPos = 0;
  vrxDirectRemaining = 0;
}

static void vrxDrainTask(void*) {
  for (;;) {
    const size_t expect = voiceRxExpect;
    if (expect == 0) {
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    uint8_t* ring = vrxRing;
    if (ring == nullptr) {
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    const size_t head = vrxHead;
    const size_t freeBytes = kVRXRingSize - (head - vrxTail);
    const int avail = logSerial.available();
    if (avail <= 0 || freeBytes == 0) {
      vTaskDelay(pdMS_TO_TICKS(1));
      continue;
    }
    const size_t n = std::min(std::min(static_cast<size_t>(avail), freeBytes), expect);
    const size_t offset = head & (kVRXRingSize - 1);
    const size_t first = std::min(n, kVRXRingSize - offset);
    vrxDrainBusy = true;
    size_t got = logSerial.readBytes(ring + offset, first);
    if (got == first && n > first) {
      got += logSerial.readBytes(ring, n - first);
    }
    vrxDrainBusy = false;
    if (got == 0) {
      vTaskDelay(pdMS_TO_TICKS(1));
      continue;
    }
    vrxHead = head + got;
    voiceRxExpect = expect - got;
    voiceRxLastMs = millis();
  }
}

void setup() {
  t1 = millis();

#if defined(ONEPAGE_S3)
  // The V3.1 wake key only holds the PMOS power latch while physically
  // pressed. Assert POWER_EN before the USB-serial settle delay, otherwise the
  // device powers off during the 250 ms wait.
  pinMode(POWER_HOLD, OUTPUT);
  digitalWrite(POWER_HOLD, HIGH);
#endif

#ifdef ENABLE_SERIAL_LOG
  // Earliest possible Serial setup. The 250 ms stall before begin() lets the
  // USB Serial/JTAG peripheral finish power-on and lets the host complete USB
  // enumeration before we touch the CDC state — otherwise cold boot races
  // and the host has to be physically replugged for logs to flow. Warm reboot
  // worked without the delay because USB was already enumerated.
  delay(250);
  Serial.begin(115200);
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
  // HWCDC's default 256 B RX queue drops bytes in the USB ISR whenever it
  // fills (bulk VOICE_RX uploads lost ~100 KB of a 181 KB burst). 16 KB gives
  // the drain task ~35 ms of scheduling slack at full USB bulk rate.
  logSerial.setRxBufferSize(16384);
#endif

  HalSystem::begin();

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_READER) ? silentRebootTarget : 0;
  silentRebootMagic = 0;
  silentRebootTarget = 0;

  gpio.begin();
  powerManager.begin();

  // SD writes on a slow/worn card can hold the shared SPI bus far longer than
  // the Arduino default 5 s task-watchdog window (observed: an 8-14 s stall
  // while pre-indexing a 36 MB image-heavy EPUB, with the render task blocked
  // on the bus and resetting the device in a loop). Widen the window so a slow
  // card degrades to a pause instead of a reboot; a genuine deadlock still
  // panics and recovers. Watch the last core's idle task (CPU1 on the dual-core
  // S3, CPU0 on the single-core C61): hardcoding bit 1 made this call fail with
  // ESP_ERR_INVALID_ARG on C61, leaving the 5 s default, so the first Home
  // render (20+ on-demand SD glyphs, ~6 s) tripped the TWDT and rebooted.
  {
    esp_task_wdt_config_t wdtConfig = {};
    wdtConfig.timeout_ms = 30000;
    wdtConfig.idle_core_mask = 1u << (CONFIG_FREERTOS_NUMBER_OF_CORES - 1);
    wdtConfig.trigger_panic = true;
    if (esp_task_wdt_reconfigure(&wdtConfig) != ESP_OK) {
      LOG_ERR("MAIN", "Task WDT reconfigure failed");
    }
  }
#if BOARD_HAS_TILT
  // X3/X4: QMI8658 gyroscope. OnePage V3.1: MSA311 accelerometer (no gyro).
  // C61 has neither and skips the probe entirely: I2C probing there (incl. the
  // GPIO0 strap) hangs into a CPU_LOCKUP.
  TILT.begin();
#endif
  // Physical RTC on X3/S3, or the SNTP-backed system clock on C61 (no RTC).
  halClock.begin();
#if BOARD_HAS_RTC
  // time() starts at 0 on every boot. Reading history and chat stamps read it
  // directly, so seed it from the RTC (kept in UTC) instead of waiting for NTP.
  halClock.seedSystemTimeFromRTC();
#endif
#if BOARD_HAS_ENV_SENSOR
  ENV_SENSOR.begin();  // SHT30 is optional; absent hardware just disables it
#endif

  LOG_INF("MAIN", "Hardware detect: %s", gpio.deviceIsX3() ? "X3" : "X4");

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }

  HalSystem::checkPanic();

  SETTINGS.loadFromFile();
  // Persistent Wi-Fi while the screen is awake: connect to the last saved
  // network at every boot/wake (deep sleep is a full reset) and hold the radio
  // with WifiIdleManager so the 60 s idle teardown never runs. Voice capture,
  // relay TTS and the digital-twin control socket therefore find Wi-Fi up
  // without the WifiSelection popup. Deep sleep still powers the radio down.
  {
    WIFI_STORE.loadFromFile();
    const WifiCredential* cred = nullptr;
    const std::string& lastSsid = WIFI_STORE.getLastConnectedSsid();
    if (!lastSsid.empty()) cred = WIFI_STORE.findCredential(lastSsid);
    if (cred == nullptr && !WIFI_STORE.getCredentials().empty()) cred = &WIFI_STORE.getCredentials().front();
    if (cred != nullptr) {
      WiFi.persistent(false);
      WiFi.mode(WIFI_STA);
      WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
      LOG_INF("WIFI", "boot connect to saved network '%s'", cred->ssid.c_str());
    }
    WIFI_IDLE.arm();
    WIFI_IDLE.hold();  // resident while awake; deep sleep tears the radio down
  }
#if BOARD_HAS_SPEAKER
  // Relay TTS reads the user's volume through this getter (the lib layer cannot
  // see CrossPointSettings). Registered once; every TtsPlayer picks up changes
  // live, including the serial SPEAK debug path.
  VoiceRelay::TtsPlayer::setVolumeSource([]() -> uint8_t { return SETTINGS.volume; });
#endif
#if defined(ONEPAGE_C61) || defined(ONEPAGE_S3)
  // OnePage bringup: force front buttons to a 1:1 layout (physical BACK/CONFIRM/
  // LEFT/RIGHT = logical), overriding any X4-specific mapping carried in a
  // settings.bin copied from another device.
  SETTINGS.frontButtonBack = CrossPointSettings::FRONT_HW_BACK;
  SETTINGS.frontButtonConfirm = CrossPointSettings::FRONT_HW_CONFIRM;
  SETTINGS.frontButtonLeft = CrossPointSettings::FRONT_HW_LEFT;
  SETTINGS.frontButtonRight = CrossPointSettings::FRONT_HW_RIGHT;
#endif
  // Digital-twin control plane: arm the v2 control connection if the relay is
  // configured. The socket is only opened once Wi-Fi is up (in the main loop),
  // so offline reading never brings the radio up for the twin's sake.
  reconfigureTwin();
  APP_STATE.loadFromFile();
  RECENT_BOOKS.loadFromFile();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
#if defined(ONEPAGE_C61)
  // BLE page-turner: only start at boot if the user's on/off switch is ON. Load
  // the bound device + learned patterns so it reconnects to the paired remote.
  if (SETTINGS.blePageTurnerOn) {
    BleReportPattern fwd;
    fwd.attrHandle = SETTINGS.bleFwdAttrHandle;
    fwd.len = SETTINGS.bleFwdLen;
    memcpy(fwd.bytes, SETTINGS.bleFwdBytes, sizeof(fwd.bytes));
    fwd.valid = SETTINGS.bleFwdLen > 0;
    BleReportPattern back;
    back.attrHandle = SETTINGS.bleBackAttrHandle;
    back.len = SETTINGS.bleBackLen;
    memcpy(back.bytes, SETTINGS.bleBackBytes, sizeof(back.bytes));
    back.valid = SETTINGS.bleBackLen > 0;
    BLE_HID_HOST.setPattern(BleHidAction::PageForward, fwd);
    BLE_HID_HOST.setPattern(BleHidAction::PageBack, back);
    // Only auto-reconnect the specific bound remote (not any nearby HID device).
    if (SETTINGS.bleDeviceValid) {
      BLE_HID_HOST.setBoundDevice(SETTINGS.bleDeviceAddr, SETTINGS.bleDeviceAddrType);
    }
    BLE_HID_HOST.start();
  }
#endif
  KOREADER_STORE.loadFromFile();
  OPDS_STORE.loadFromFile();
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);

  const auto wakeupReason = gpio.getWakeupReason();
  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      LOG_DBG("MAIN", "Verifying power button press duration");
      gpio.verifyPowerButtonWakeup(SETTINGS.getPowerButtonDuration(),
                                   SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      // If USB power caused a cold boot, go back to sleep
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
      powerManager.startDeepSleep(gpio);
      break;
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  // Recovery firmware mode: hold left side button (BTN_UP) together with the power button at
  // boot to skip directly to the SD-card firmware update screen. Useful on devices where USB
  // flashing has been locked down (e.g. recent X3 firmware).
  bool recoveryFirmwareMode = false;
  if (wakeupReason == HalGPIO::WakeupReason::PowerButton) {
    // Refresh the cached button state a few times — isPressed() needs ~half a second to settle
    // after boot per the HalGPIO contract. Use a millis-based deadline so we always wait the full
    // settle window even if the loop body takes longer than expected on slow boots.
    const unsigned long settleStart = millis();
    while (millis() - settleStart < 500) {
      gpio.update();
      delay(10);
    }
    if (gpio.isPressed(HalGPIO::BTN_UP)) {
      recoveryFirmwareMode = true;
      LOG_INF("MAIN", "Recovery firmware mode (UP + POWER held at boot)");
    }
  }

  // First serial output only here to avoid timing inconsistencies for power button press duration verification
  LOG_DBG("MAIN", "Starting CrossPoint version " CROSSPOINT_VERSION);

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  const BootResume resume = isSilentReboot              ? BootResume::Silent
                            : !APP_STATE.showBootScreen ? BootResume::QuickResume
                                                        : BootResume::Splash;

  setupDisplayAndFonts(resume != BootResume::Splash);

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::QuickResume:
      // One-shot flag: re-arm the splash for the next non-quick-resume boot. Save
      // before any painting so a hang in the blocking paint path can't strand
      // us in a quick-resume-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (loadSleepFrameBuffer()) {
        // Frame restored: swap the sleep moon for the loading icon.
        const auto pageHeight = renderer.getScreenHeight();
        renderer.drawImage(LoadingIcon, 0, pageHeight - LOADINGICON_HEIGHT, LOADINGICON_WIDTH, LOADINGICON_HEIGHT);
        renderer.displayBuffer(HalDisplay::HALF_REFRESH);
      } else {
        activityManager.goToBoot();  // frame file missing, fall back to the splash
        activityManager.waitForBootAnimation();
      }
      break;
    case BootResume::Splash:
      activityManager.goToBoot();
      activityManager.waitForBootAnimation();
      break;
  }

  if (recoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivity(
        std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
  } else if (HalSystem::isRebootFromPanic()) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             mappedInputManager.isPressed(MappedInputManager::Button::Back) || APP_STATE.readerActivityLoadCount > 0) {
    // Boot to home screen if no book is open, last sleep was not from reader, back button is held, or reader activity
    // crashed (indicated by readerActivityLoadCount > 0)
    activityManager.goHome();
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    activityManager.goToReader(path);
  }

  if (resume == BootResume::Silent) {
    // Block until the first paint physically completes. refreshDisplay()
    // waits on the panel BUSY pin so when this returns the user can see the
    // new activity. Without the wait, an edge captured by gpio.update()
    // during boot dispatches against an invisible Home and the default
    // selectorIndex=0 opens the most-recent book.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
  }

  // Ensure we're not still holding the power button before leaving setup
  waitForPowerRelease();
  allowSleepAt = millis() + 2000;
  vrxRing = static_cast<uint8_t*>(heap_caps_malloc(kVRXRingSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (vrxRing == nullptr) {
    vrxRing = static_cast<uint8_t*>(heap_caps_malloc(kVRXRingSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  if (vrxRing == nullptr) {
    LOG_ERR("MAIN", "OOM: vrx ring (%u bytes)", static_cast<unsigned>(kVRXRingSize));
  }
  xTaskCreate(vrxDrainTask, "vrxDrain", 3072, nullptr, 3, nullptr);
}

// Serial debug key names -> hardware button index (CMD:KEY / CMD:KEYHOLD).
static int keyNameToIndex(const String& key) {
  if (key == "back") {
    return HalGPIO::BTN_BACK;
  }
  if (key == "ok") {
    return HalGPIO::BTN_CONFIRM;
  }
  if (key == "left") {
    return HalGPIO::BTN_LEFT;
  }
  if (key == "right") {
    return HalGPIO::BTN_RIGHT;
  }
  if (key == "up") {
    return HalGPIO::BTN_UP;
  }
  if (key == "down") {
    return HalGPIO::BTN_DOWN;
  }
  if (key == "power") {
    return HalGPIO::BTN_POWER;
  }
  return -1;
}

// Debug console hook for the sync outbox (V1-06). Blocking by design: it runs
// from the serial command handler, not the reader loop. Pushes every queued
// batch, so a >50-op outbox drains instead of being cleared after one round.
static void runSyncPush() {
  CLOUD_CFG.load();
  const Sync::RunSummary sum = Sync::pushAll(CLOUD_CFG.relayUrl, CLOUD_CFG.relayToken, CLOUD_CFG.relayDeviceId);
  logSerial.printf("SYNC_PUSH result=%s http=%d batches=%u acked=%u failed=%u remaining=%u\n",
                   Sync::Client::resultName(sum.result), sum.httpStatus, static_cast<unsigned>(sum.batches),
                   static_cast<unsigned>(sum.acked), static_cast<unsigned>(sum.failed),
                   static_cast<unsigned>(sum.remaining));
}

// Debug: stream a file to the serial console between BEGIN/END markers, so a
// device check never needs the SD card pulled. Path is printed with its size.
static void dumpFileToSerial(const char* label, const char* path) {
  HalFile f;
  if (!Storage.openFileForRead("RH", path, f)) {
    logSerial.printf("%s missing: %s\n", label, path);
    return;
  }
  logSerial.printf("%s_BEGIN %s (%u bytes)\n", label, path, static_cast<unsigned>(f.size()));
  char buf[256];
  int r;
  while ((r = f.read(buf, sizeof(buf))) > 0) {
    logSerial.write(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(r));
  }
  logSerial.printf("\n%s_END\n", label);
}

void loop() {
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;

  gpio.update();
#if defined(ONEPAGE_C61)
  // Feed BLE page-turner key events into the input pipeline as synthetic side-
  // button presses, right after the per-frame gpio.update() and before any
  // activity->loop() reads wasPressed(). Forward -> BTN_DOWN, back -> BTN_UP:
  // the BLE keys behave like the physical side buttons, so the reader's
  // PageForward/PageBack mapping (incl. sideButtonLayout swap) applies. No-op
  // when the BLE host isn't running (drainPendingActions returns 0).
  {
    const uint8_t bleActions = BLE_HID_HOST.drainPendingActions();
    if (bleActions & (1u << static_cast<uint8_t>(BleHidAction::PageForward))) {
      gpio.injectPress(HalGPIO::BTN_DOWN);
    }
    if (bleActions & (1u << static_cast<uint8_t>(BleHidAction::PageBack))) {
      gpio.injectPress(HalGPIO::BTN_UP);
    }
  }
#endif
  UiSound::poll();

#if BOARD_HAS_TILT
  TILT.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity());
#endif
  const unsigned long afterInputMs = millis();

  renderer.setFadingFix(SETTINGS.fadingFix);
  renderer.setRefreshCadence(SETTINGS.getRefreshFrequency());

  if (Serial && millis() - lastMemPrint >= 10000) {
    // Raw heap_caps_* for the PSRAM columns, not ESP.getPsramSize()/FreePsram():
    // those gate on psramFound(), which reports 0 on this build even though the
    // SPIRAM heap is live (measured: the voice client's buffers are served
    // from MALLOC_CAP_SPIRAM while the same line prints PsramT: 0). A column
    // that always says "no PSRAM" would send every reader down the wrong path.
    LOG_INF("MEM", "Free: %d bytes, Total: %d bytes, Min Free: %d bytes, MaxAlloc: %d bytes PsramT: %u PsramF: %u",
            ESP.getFreeHeap(), ESP.getHeapSize(), ESP.getMinFreeHeap(), ESP.getMaxAllocHeap(),
            static_cast<unsigned>(heap_caps_get_total_size(MALLOC_CAP_SPIRAM)),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    lastMemPrint = millis();
  }

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  // CMD:VOICE_RX arms a raw PCM upload: vrxDrainTask moves the binary bytes
  // into vrxRing; pair them into int16 samples here (odd bytes carried across
  // chunks) and feed the recorder.
  // Buffered capture upload: pull the burst straight into PSRAM. The host
  // writes at USB bulk rate and the 16 KB CDC ring must be emptied promptly
  // (the ISR drops bytes when it fills), so read a few KB every loop tick.
  const size_t directRemaining = vrxDirectRemaining;
  if (directRemaining > 0) {
    const int avail = logSerial.available();
    if (avail > 0) {
      const size_t n = std::min(std::min(static_cast<size_t>(avail), directRemaining), static_cast<size_t>(4096));
      const size_t got = logSerial.readBytes(vrxBuf + vrxBufPos, n);
      vrxBufPos += got;
      vrxDirectRemaining = directRemaining - got;
      vrxDirectLastMs = millis();
      if (vrxDirectRemaining == 0) {
        vrxBufReady = true;
        LOG_INF("MTG", "buffered PCM upload done (%u bytes)", static_cast<unsigned>(vrxBufPos));
      }
    } else if (millis() - vrxDirectLastMs > 30000) {
      // Host vanished mid-upload: settle the round with what arrived.
      activityManager.injectAudioEnd();
      logSerial.println("VOICE_RX timeout (partial capture settled)");
      vrxBufferedReset();
    }
  }
  if ((voiceRxExpect > 0 || vrxHead != vrxTail) && vrxRing != nullptr) {
    static uint8_t carry = 0;
    static bool haveCarry = false;
    int16_t samples[1024];
    size_t ns = 0;
    while (vrxHead != vrxTail && ns < 1024) {
      const uint8_t b = vrxRing[vrxTail & (kVRXRingSize - 1)];
      vrxTail++;
      if (haveCarry) {
        samples[ns++] = static_cast<int16_t>(static_cast<uint16_t>(carry) | (static_cast<uint16_t>(b) << 8));
        haveCarry = false;
      } else {
        carry = b;
        haveCarry = true;
      }
    }
    if (ns > 0) {
      activityManager.injectAudioChunk(samples, ns);
    }
    if (voiceRxExpect == 0 && vrxHead == vrxTail) {
      haveCarry = false;
    }
    if (voiceRxExpect > 0 && millis() - voiceRxLastMs > 30000) {
      // Host vanished mid-upload: settle the round with what arrived instead
      // of blocking the command parser forever.
      while (vrxDrainBusy) {
        delay(1);
      }
      voiceRxExpect = 0;
      vrxTail = vrxHead;
      haveCarry = false;
      activityManager.injectAudioEnd();
      if (vrxBuf != nullptr) vrxBufferedReset();
      logSerial.println("VOICE_RX timeout (partial capture settled)");
    }
  }
  // Buffered upload finished: feed the relay one 40 ms frame per tick, exactly
  // like the microphone would. The budget caps catch-up after a long render so
  // the main loop never stalls on a burst.
  if (vrxBufReady && !vrxReplayActive) {
    vrxBufReady = false;
    vrxReplayActive = true;
    vrxReplayPos = 0;
    vrxReplayStartMs = millis();
    vrxReplayNextMs = vrxReplayStartMs;
    LOG_INF("MTG", "replaying buffered PCM (%u bytes)", static_cast<unsigned>(vrxBufBytes));
  }
  if (vrxReplayActive) {
    int budget = 3;
    while (budget-- > 0 && static_cast<int32_t>(millis() - vrxReplayNextMs) >= 0) {
      const size_t samples = std::min<size_t>(640, (vrxBufBytes - vrxReplayPos) / 2);
      if (samples == 0) {
        vrxBufferedReset();
        break;
      }
      if (!activityManager.injectAudioChunk(reinterpret_cast<const int16_t*>(vrxBuf + vrxReplayPos), samples)) {
        LOG_INF("MTG", "buffered PCM replay cancelled");
        activityManager.injectAudioEnd();  // release the capture the begin armed
        vrxBufferedReset();
        break;
      }
      vrxReplayPos += samples * sizeof(int16_t);
      vrxReplayNextMs += 40;
      if (vrxReplayPos >= vrxBufBytes) {
        LOG_INF("MTG", "buffered PCM replay done (%u ms wall)", static_cast<unsigned>(millis() - vrxReplayStartMs));
        const bool ok = activityManager.injectAudioEnd();
        LOG_INF("MTG", "buffered capture end %s", ok ? "accepted" : "rejected");
        vrxBufferedReset();
        break;
      }
    }
  }
  const unsigned long beforeSerialMs = millis();
  if (voiceRxExpect == 0 && vrxDirectRemaining == 0 && vrxHead == vrxTail && logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      if (cmd == "HWTEST") {
        runHardwareSelfTest();
      } else if (cmd == "SENSORS") {
        runSensorReport();
      } else if (cmd == "MIC") {
        runAudioLoopback(2);
#if BOARD_HAS_SPEAKER
      } else if (cmd == "SPKMAX") {
        runMaxVolumeTest(3);
#endif
#if BOARD_HAS_ACCEL
      } else if (cmd == "IMU") {
        runAccelReport();
#endif
      } else if (cmd == "SCREENSHOT") {
        // A key press may still be rendering (cold glyph loads and EPD refresh
        // take seconds); dumping mid-render ships a half-drawn page. Wait for
        // the render task to go idle, then hold the render lock for the whole
        // dump so no new render can modify the framebuffer mid-frame.
        //
        // This path blocks the main loop for the whole export, which is where
        // physical taps used to disappear. Keep sampling buttons (latched by
        // InputManager) and the tilt gesture here so a page turn started
        // during the dump still reaches the activity once it returns.
        const auto pollInputsWhileBlocked = []() {
          gpio.pollWhileBlocked();
#if BOARD_HAS_TILT
          TILT.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity());
#endif
        };
        const unsigned long renderWaitStart = millis();
        for (;;) {
          while (activityManager.isRendering() && millis() - renderWaitStart < 10000) {
            // This path can block the main loop for seconds. Sample the buttons
            // while waiting so a physical tap during the wait is not lost.
            pollInputsWhileBlocked();
            delay(10);
          }
          // A render notification may be queued but not yet picked up by the
          // render task; give it a scheduling window before freezing the frame.
          pollInputsWhileBlocked();
          delay(30);
          if (!activityManager.isRendering() || millis() - renderWaitStart >= 10000) {
            break;
          }
        }
        RenderLock dumpLock;
        // flush() with the global 1 ms TX timeout DISCARDS the whole TX ring
        // when the USB ISR makes no progress within 1 ms, silently shortening
        // the frame on the wire while `sent` still counts ring accepts — the
        // host then stays in binary mode and eats the next START line. Give
        // the dump a real drain budget and restore the load-bearing 1 after.
        logSerial.setTxTimeoutMs(1000);
        // Keep other tasks' log lines out of the TX ring until END is flushed;
        // interleaved text corrupts the binary frame on the host.
        loggingBeginSerialDump();
        const uint32_t bufferSize = display.getBufferSize();
        uint8_t* buf = display.getFrameBuffer();
        uint32_t crc = 2166136261u;
        for (uint32_t i = 0; i < bufferSize; i++) crc = (crc ^ buf[i]) * 16777619u;
        logSerial.printf("FBPTR:%p CRC:%08X\n", static_cast<void*>(buf), crc);
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        // HWCDC's TX ring is 256 B (HWCDC::begin -> setTxBufferSize(256)) and
        // write() gives up the moment it fills, so one 48 KB write delivers only
        // the first ~256 B. Chunk to half the ring, retry whatever write() could
        // not take (the ISR drains 64 B per USB packet), and flush between
        // chunks so the next one always finds room. SCREENSHOT_SENT reports what
        // actually made it out — a short count means the host stopped reading.
        constexpr uint32_t CHUNK = 128;
        uint32_t sent = 0;
        for (uint32_t off = 0; off < bufferSize; off += CHUNK) {
          const uint32_t n = (bufferSize - off < CHUNK) ? bufferSize - off : CHUNK;
          uint32_t part = 0;
          uint32_t spins = 0;
          // Allow 1 s of no progress per chunk: observed stalls while another
          // task drives the panel/SD (flash cache off) run past the old 100 ms
          // budget, and a chunk abandoned halfway shortens the payload.
          while (part < n && spins < 1000) {
            // The dump holds the main loop here for the whole frame; keep
            // polling buttons so physical taps still reach the activity loop
            // after the dump instead of vanishing.
            pollInputsWhileBlocked();
            const size_t written = logSerial.write(buf + off + part, n - part);
            if (written == 0) {
              delay(1);
              ++spins;
              continue;
            }
            part += static_cast<uint32_t>(written);
            spins = 0;
          }
          sent += part;
          logSerial.flush();
        }
        if (sent < bufferSize) {
          // A chunk abandoned mid-stall shortens the payload and desyncs the
          // host's binary framing: it stays in binary mode, eats the next
          // SCREENSHOT_START line as frame data, and leaks the rest of the
          // following frame into the log stream (swallowing CMD lines).
          // Pad to the declared length; the CRC mismatch makes the host
          // retry with intact framing.
          static const uint8_t zeros[CHUNK] = {};
          for (uint32_t off = sent; off < bufferSize; off += CHUNK) {
            const uint32_t n = (bufferSize - off < CHUNK) ? bufferSize - off : CHUNK;
            uint32_t part = 0;
            uint32_t spins = 0;
            while (part < n && spins < 1000) {
              pollInputsWhileBlocked();
              const size_t written = logSerial.write(zeros + part, n - part);
              if (written == 0) {
                delay(1);
                ++spins;
                continue;
              }
              part += static_cast<uint32_t>(written);
              spins = 0;
            }
            sent += part;
            logSerial.flush();
            if (part < n) {
              break;
            }
          }
        }
        logSerial.printf("SCREENSHOT_SENT:%u\n", static_cast<unsigned>(sent));
        logSerial.printf("SCREENSHOT_END\n");
        logSerial.flush();
        logSerial.setTxTimeoutMs(1);
        loggingEndSerialDump();
      } else if (cmd == "PRE_OFF") {
        PreIndexer::getInstance().pause();
      } else if (cmd == "PRE_ON") {
        PreIndexer::getInstance().resume();
      } else if (cmd == "PRE_DUMP") {
        PreIndexer::getInstance().dumpState();
      } else if (cmd == "SYNC_STATUS") {
        const Sync::Stats s = Sync::stats();
        logSerial.printf("SYNC_STATUS lines=%u bytes=%u\n", static_cast<unsigned>(s.lines),
                         static_cast<unsigned>(s.bytes));
      } else if (cmd == "SYNC_PUSH") {
        runSyncPush();
      } else if (cmd == "RH_DUMP" || cmd.startsWith("RH_DUMP ")) {
        // Debug: print one day's reading-session JSONL straight from the SD.
        // Usage: CMD:RH_DUMP [YYYY-MM-DD] (defaults to today in the configured
        // offset). Keeps device verification from needing a card pull.
        char day[ChatLog::ChatHistoryFormat::DATE_PATH_SIZE] = {};
        if (cmd.length() > 8) {
          snprintf(day, sizeof(day), "%.*s.jsonl", static_cast<int>(cmd.length() - 8), cmd.c_str() + 8);
        } else if (!ChatLog::ChatHistoryFormat::dayPath(day, ChatLog::nowEpochMs(), SETTINGS.clockUtcOffsetQ)) {
          logSerial.println("RH_DUMP no sane clock");
        }
        if (day[0] != '\0') {
          char path[64];
          const int n = snprintf(path, sizeof(path), "%s/%s", ReadingHistory::DIR, day);
          if (n <= 0 || static_cast<size_t>(n) >= sizeof(path)) {
            logSerial.println("RH_DUMP path too long");
          } else {
            dumpFileToSerial("RH_DUMP", path);
          }
        }
      } else if (cmd == "RH_AGG" || cmd.startsWith("RH_AGG ")) {
        // Debug: rebuild one day's RH-02 aggregate from its history file, then
        // print the year document. Usage: CMD:RH_AGG [YYYY-MM-DD] (defaults to
        // today in the configured offset). Verifies the aggregate without
        // opening the stats view.
        char day[ChatLog::ChatHistoryFormat::DATE_PATH_SIZE] = {};
        if (cmd.length() > 7) {
          snprintf(day, sizeof(day), "%.*s", static_cast<int>(cmd.length() - 7), cmd.c_str() + 7);
        } else if (!ChatLog::ChatHistoryFormat::dayPath(day, ChatLog::nowEpochMs(), SETTINGS.clockUtcOffsetQ)) {
          logSerial.println("RH_AGG no sane clock");
        }
        if (day[0] != '\0') {
          const bool ok = ReadingHistory::updateDayAggregate(day);
          logSerial.printf("RH_AGG %s: %s\n", day, ok ? "ok" : "failed");
          int year = 0;
          int month = 0;
          int dom = 0;
          if (ChatLog::ChatHistoryFormat::parseDayDate(day, year, month, dom)) {
            char path[64];
            const int n = snprintf(path, sizeof(path), "%s/%04d.json", ReadingHistory::AGGREGATE_DIR, year);
            if (n > 0 && static_cast<size_t>(n) < sizeof(path)) dumpFileToSerial("RH_AGG_DUMP", path);
          }
        }
      } else if (cmd == "RH_AGG_DROP" || cmd.startsWith("RH_AGG_DROP ")) {
        // Debug: delete the year aggregate so the stats view exercises its
        // history fallback (RH-02/RH-03 device checks). Usage:
        // CMD:RH_AGG_DROP [YYYY-MM-DD] (defaults to today).
        char day[ChatLog::ChatHistoryFormat::DATE_PATH_SIZE] = {};
        if (cmd.length() > 12) {
          snprintf(day, sizeof(day), "%.*s", static_cast<int>(cmd.length() - 12), cmd.c_str() + 12);
        } else if (!ChatLog::ChatHistoryFormat::dayPath(day, ChatLog::nowEpochMs(), SETTINGS.clockUtcOffsetQ)) {
          logSerial.println("RH_AGG_DROP no sane clock");
        }
        if (day[0] != '\0') {
          int year = 0;
          int month = 0;
          int dom = 0;
          if (!ChatLog::ChatHistoryFormat::parseDayDate(day, year, month, dom)) {
            logSerial.printf("RH_AGG_DROP bad date: %s\n", day);
          } else {
            char path[64];
            const int n = snprintf(path, sizeof(path), "%s/%04d.json", ReadingHistory::AGGREGATE_DIR, year);
            if (n <= 0 || static_cast<size_t>(n) >= sizeof(path)) {
              logSerial.println("RH_AGG_DROP path too long");
            } else {
              const bool removed = Storage.remove(path);
              logSerial.printf("RH_AGG_DROP %s: %s\n", path, removed ? "removed" : "not present");
            }
          }
        }
      } else if (cmd == "PLAN_DUMP") {
        // Debug: print the RP-01/02 files so device checks do not need a card
        // pull. Paths mirror ReadingPlan::PLANS_PATH / SLOTS_PATH.
        dumpFileToSerial("PLAN_DUMP", "/.crosspoint/plans/plans.json");
        dumpFileToSerial("SLOTS_DUMP", "/.crosspoint/plans/slots.json");
      } else if (cmd == "SDTEST") {
        // SD throughput vs CPU frequency. SdFat polls the wire byte by byte, so
        // the transfer rate may track the CPU rather than the SPI clock — and
        // main() drops the CPU to 10 MHz after IDLE_POWER_SAVING_MS (2 s) of
        // no *button* activity, which a serial command is not. Every earlier
        // probe therefore ran at 10 MHz. Run the same benchmark twice with the
        // frequency clamped by hand: if the full-speed pass is many times
        // faster, power management is what starves the card. Internal-DRAM
        // buffer so the source of the bytes cannot be a variable.
        constexpr size_t kPayload = 16 * 1024;
        uint8_t* raw = static_cast<uint8_t*>(heap_caps_malloc(kPayload, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (!raw) {
          logSerial.println("SDTEST OOM");
        } else {
          for (size_t i = 0; i < kPayload; i++) raw[i] = static_cast<uint8_t>(i * 31 + 7);
          const char* path = "/.crosspoint/_sdtest.bin";
          struct Shape {
            const char* name;
            size_t call;
          };
          static const Shape shapes[] = {{"1 x 16K", kPayload}, {"4 x 4K", 4096}, {"32 x 512", 512}};
          auto ms = [](int64_t us) { return static_cast<double>(us) / 1000.0; };
          auto kbs = [](size_t n, int64_t us) {
            return us > 0 ? static_cast<double>(n) / static_cast<double>(us) * 1e6 / 1024.0 : 0.0;
          };

          auto run = [&](const char* tag) {
            logSerial.printf("SDTEST [%s] cpu=%d MHz\n", tag, getCpuFrequencyMhz());
            // Bus ceiling with the card deselected (SdFat leaves CS high
            // between transactions, so the card ignores these clocks). Only the
            // SPI driver and the wire are in the path.
            {
              constexpr uint32_t kChunk = 1024;
              constexpr uint32_t kIters = 64;
              SPI.beginTransaction(SPISettings(20000000, MSBFIRST, SPI_MODE0));
              const int64_t t0 = esp_timer_get_time();
              for (uint32_t i = 0; i < kIters; i++) SPI.transferBytes(raw, raw + kChunk, kChunk);
              const int64_t t1 = esp_timer_get_time();
              SPI.endTransaction();
              const size_t n = kChunk * kIters;
              logSerial.printf("SDTEST [%s] spi-bulk CS-high %u B  %.1f ms (%.1f KB/s)\n", tag,
                               static_cast<unsigned>(n), ms(t1 - t0), kbs(n, t1 - t0));
              delay(1);
            }
            for (const Shape& s : shapes) {
              int64_t t0 = 0, t1 = 0, t2 = 0;
              size_t done = 0;
              bool opened = false;
              {
                HalFile f;
                opened = Storage.openFileForWrite("SDTEST", path, f);
                if (opened) {
                  t0 = esp_timer_get_time();
                  while (done < kPayload) {
                    const size_t n = (s.call < kPayload - done) ? s.call : kPayload - done;
                    if (f.write(raw, n) != n) break;
                    done += n;
                  }
                  t1 = esp_timer_get_time();
                  f.flush();
                  t2 = esp_timer_get_time();
                }
              }
              if (!opened) {
                logSerial.printf("SDTEST [%s] open failed\n", tag);
                return;
              }
              logSerial.printf("SDTEST [%s] write %-9s %u B  %.1f ms (%.1f KB/s)  flush %.1f ms\n", tag, s.name,
                               static_cast<unsigned>(done), ms(t1 - t0), kbs(done, t1 - t0), ms(t2 - t1));
              delay(1);
            }
            HalFile f;
            if (Storage.openFileForRead("SDTEST", path, f)) {
              const int64_t t0 = esp_timer_get_time();
              size_t rd = 0;
              while (rd < kPayload) {
                const size_t n = (4096 < kPayload - rd) ? 4096 : kPayload - rd;
                const int r = f.read(raw, n);
                if (r <= 0) break;
                rd += static_cast<size_t>(r);
              }
              const int64_t t1 = esp_timer_get_time();
              logSerial.printf("SDTEST [%s] read  4 x 4K    %u B  %.1f ms (%.1f KB/s)\n", tag,
                               static_cast<unsigned>(rd), ms(t1 - t0), kbs(rd, t1 - t0));
            } else {
              logSerial.printf("SDTEST [%s] read open failed\n", tag);
            }
            // Same payload written through a Print&, which is the path ZipFile
            // and every other Print-taking writer use. HalFile must override
            // Print's bulk write or this falls back to per-byte write(uint8_t).
            {
              HalFile f;
              if (Storage.openFileForWrite("SDTEST", path, f)) {
                Print& out = f;
                int64_t t0 = 0, t1 = 0;
                size_t done = 0;
                t0 = esp_timer_get_time();
                while (done < kPayload) {
                  const size_t n = (4096 < kPayload - done) ? 4096 : kPayload - done;
                  if (out.write(raw + done, n) != n) break;
                  done += n;
                }
                t1 = esp_timer_get_time();
                f.flush();
                logSerial.printf("SDTEST [%s] print  4 x 4K    %u B  %.1f ms (%.1f KB/s)\n", tag,
                                 static_cast<unsigned>(done), ms(t1 - t0), kbs(done, t1 - t0));
              } else {
                logSerial.printf("SDTEST [%s] print open failed\n", tag);
              }
            }
            delay(1);
          };

          powerManager.setPowerSaving(true);
          run("low");
          powerManager.setPowerSaving(false);
          run("full");

          Storage.remove(path);
          heap_caps_free(raw);
          logSerial.println("SDTEST_END");
        }
      } else if (cmd == "MEM") {
        // Debug: on-demand heap snapshot (the periodic MEM log can be up to
        // 10 s late during a long reader rebuild).
        logSerial.printf("MEM free=%u min=%u max=%u intFree=%u intMax=%u dmaFree=%u psramFree=%u\n",
                         static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMinFreeHeap()),
                         static_cast<unsigned>(ESP.getMaxAllocHeap()),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                         static_cast<unsigned>(
                             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
      } else if (cmd == "DIAG") {
        // Debug: persisted control settings + raw input/tilt hardware state.
        uint8_t downMask = 0;
        for (uint8_t b = 0; b <= HalGPIO::BTN_POWER; ++b) {
          if (gpio.isPressed(b)) downMask |= static_cast<uint8_t>(1u << b);
        }
        logSerial.printf(
            "DIAG cfg shortPwrBtn=%u tilt=%u sideLayout=%u longPressBtn=%u longPressMenu=%u orient=%u "
            "frontFollow=%u frontMap=%u,%u,%u,%u voiceRelay=%u voiceAutoSend=%u sleepMin=%u sound=%u vol=%u\n",
            SETTINGS.shortPwrBtn, SETTINGS.tiltPageTurn, SETTINGS.sideButtonLayout, SETTINGS.longPressButtonBehavior,
            SETTINGS.longPressMenuFunction, SETTINGS.orientation, SETTINGS.frontButtonFollowOrientation,
            SETTINGS.frontButtonBack, SETTINGS.frontButtonConfirm, SETTINGS.frontButtonLeft, SETTINGS.frontButtonRight,
            SETTINGS.voiceRelayEnabled, SETTINGS.voiceAutoSend, SETTINGS.sleepTimeoutMinutes, SETTINGS.soundFeedback,
            SETTINGS.volume);
#if defined(ONEPAGE_S3) || defined(ONEPAGE_C61)
        const int adcRaw = analogRead(InputManager::BUTTON_ADC_PIN);
        const int adcMv = analogReadMilliVolts(InputManager::BUTTON_ADC_PIN);
        logSerial.printf("DIAG input adcRaw=%d adcMv=%d up=%d down=%d power=%d usb=%d downMask=0x%02X\n", adcRaw, adcMv,
                         digitalRead(InputManager::BTN_UP_PIN), digitalRead(InputManager::BTN_DOWN_PIN),
                         digitalRead(InputManager::POWER_BUTTON_PIN), gpio.isUsbConnected() ? 1 : 0, downMask);
#else
        logSerial.printf("DIAG input downMask=0x%02X\n", downMask);
#endif
        logSerial.printf("DIAG tilt available=%d inReader=%d mode=%u\n", TILT.isAvailable() ? 1 : 0,
                         activityManager.isReaderActivity() ? 1 : 0, SETTINGS.tiltPageTurn);
      } else if (cmd.startsWith("SETOPT ")) {
        // Debug: set one whitelisted persisted setting for hardware scenarios.
        // Usage: CMD:SETOPT <key> <value>
        String args = cmd.substring(7);
        args.trim();
        const int sp = args.indexOf(' ');
        if (sp <= 0) {
          logSerial.println("SETOPT bad args");
        } else {
          const String key = args.substring(0, sp);
          const int value = args.substring(sp + 1).toInt();
          bool ok = true;
          if (key == "shortPwrBtn") {
            SETTINGS.shortPwrBtn = static_cast<uint8_t>(value);
          } else if (key == "tiltPageTurn") {
            SETTINGS.tiltPageTurn = static_cast<uint8_t>(value);
          } else if (key == "sideButtonLayout") {
            SETTINGS.sideButtonLayout = static_cast<uint8_t>(value);
          } else if (key == "longPressButtonBehavior") {
            SETTINGS.longPressButtonBehavior = static_cast<uint8_t>(value);
          } else if (key == "orientation") {
            SETTINGS.orientation = static_cast<uint8_t>(value);
          } else if (key == "frontButtonFollowOrientation") {
            SETTINGS.frontButtonFollowOrientation = static_cast<uint8_t>(value);
          } else if (key == "voiceAutoSend") {
            SETTINGS.voiceAutoSend = static_cast<uint8_t>(value);
          } else {
            ok = false;
          }
          if (ok) {
            const bool saved = SETTINGS.saveToFile();
            logSerial.printf("SETOPT %s=%d saved=%d\n", key.c_str(), value, saved ? 1 : 0);
          } else {
            logSerial.printf("SETOPT unknown key %s\n", key.c_str());
          }
        }
      } else if (cmd == "GO_HOME") {
        // Debug: fresh home screen (selector resets to the preview tile), so
        // scripted tours can address grid tiles by counted Down presses.
        activityManager.goHome(HomeMenuItem::NONE, /*inheritCurrentTile=*/false);
        logSerial.println("GO_HOME ok");
      } else if (cmd == "GO_VOICE") {
        // Debug: jump straight to the voice screen (no menu navigation).
        activityManager.goToVoice();
      } else if (cmd == "GO_CALENDAR") {
        // Debug: jump straight to the 万年历 page.
        activityManager.goToCalendar();
      } else if (cmd == "GO_SETTINGS") {
        // Debug: jump straight to the settings list (device tests drive it
        // with CMD:KEY instead of walking the home grid first).
        activityManager.goToSettings();
      } else if (cmd == "CLOUD") {
        // Debug: report the relay configuration (token as a presence flag).
        logSerial.printf("CLOUD url=%s deviceId=%s tokenSet=%d\n", CLOUD_CFG.relayUrl, CLOUD_CFG.relayDeviceId,
                         CLOUD_CFG.relayToken[0] ? 1 : 0);
      } else if (cmd.startsWith("DEVICEID ")) {
        // Debug: set the X-Device-Id the relay authenticates, without the web UI.
        const char* id = cmd.c_str() + 9;
        if (strlen(id) > 0 && strlen(id) < CloudConfig::RELAY_DEVICE_ID_SIZE) {
          CLOUD_CFG.load();  // save() writes every field; without this a fresh boot wipes the others
          snprintf(CLOUD_CFG.relayDeviceId, sizeof(CLOUD_CFG.relayDeviceId), "%s", id);
          const bool ok = CLOUD_CFG.save();
          logSerial.printf("DEVICEID saved=%d id=%s\n", ok ? 1 : 0, CLOUD_CFG.relayDeviceId);
          reconfigureTwin();
        } else {
          logSerial.println("DEVICEID bad id (1..39 chars)");
        }
      } else if (cmd.startsWith("RELAY ")) {
        // Debug: provision the relay endpoint/token from serial, so the device
        // can be set up without the settings web page. Format: RELAY <url>|<token>
        const int sep = cmd.indexOf('|');
        if (sep > 6) {
          const String url = cmd.substring(6, sep);
          const String token = cmd.substring(sep + 1);
          if (url.length() >= CloudConfig::RELAY_URL_SIZE || token.length() >= CloudConfig::TOKEN_SIZE) {
            logSerial.println("RELAY value too long");
          } else {
            CLOUD_CFG.load();  // save() writes every field; without this a fresh boot wipes deviceId
            snprintf(CLOUD_CFG.relayUrl, sizeof(CLOUD_CFG.relayUrl), "%s", url.c_str());
            snprintf(CLOUD_CFG.relayToken, sizeof(CLOUD_CFG.relayToken), "%s", token.c_str());
            const bool ok = CLOUD_CFG.save();
            logSerial.printf("RELAY saved=%d url=%s tokenLen=%u\n", ok ? 1 : 0, CLOUD_CFG.relayUrl,
                             static_cast<unsigned>(token.length()));
            reconfigureTwin();
          }
        } else {
          logSerial.println("RELAY bad args (RELAY <url>|<token>)");
        }
#if BOARD_HAS_SPEAKER
      } else if (cmd.startsWith("SPEAK ")) {
        // Debug: read text aloud through the relay's TTS socket. The reader
        // side of read-aloud is not wired into the UI yet, so this is the only
        // way to exercise the speaker path end to end from serial.
        const char* text = cmd.c_str() + 6;  // cmd is an Arduino String
        logSerial.printf("SPEAK chars=%u wifi=%d\n", static_cast<unsigned>(strlen(text)),
                         WiFi.status() == WL_CONNECTED ? 1 : 0);
        logSerial.flush();
        VoiceRelay::TtsPlayer player;
        const VoiceRelay::TtsPlayer::Result result = player.speak(text, "zh");
        logSerial.printf("SPEAK result=%s\n", VoiceRelay::TtsPlayer::resultName(result));
      } else if (cmd == "SOUNDTEST") {
        // Debug: exercise the three UI tones end to end (settings gate aside)
        // and report the gate, so the amp path can be checked from serial.
        logSerial.printf("SOUNDTEST soundFeedback=%u\n", SETTINGS.soundFeedback);
        const bool saved = SETTINGS.soundFeedback;
        SETTINGS.soundFeedback = 1;
        UiSound::key();
        delay(120);
        UiSound::pageTurn();
        delay(120);
        UiSound::alert();
        UiSound::poll();
        SETTINGS.soundFeedback = saved;
        logSerial.println("SOUNDTEST_END");
#endif
      } else if (cmd.startsWith("SETDATE ")) {
        // Debug: set the RTC without Wi-Fi so the date-dependent screens can be
        // exercised offline. Format: SETDATE yyyy-mm-dd HH:MM[:SS]
        unsigned y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
        const int n = sscanf(cmd.c_str() + 8, "%u-%u-%u %u:%u:%u", &y, &mo, &d, &hh, &mm, &ss);
        if (n >= 5 && y >= 2000 && y <= 2099) {
          const bool ok =
              halClock.setDateTime(static_cast<uint16_t>(y), static_cast<uint8_t>(mo), static_cast<uint8_t>(d),
                                   static_cast<uint8_t>(hh), static_cast<uint8_t>(mm), static_cast<uint8_t>(ss));
          const HalClock::DateTime dt = halClock.getDateTime();
          logSerial.printf("SETDATE ok=%d now=%04u-%02u-%02u %u valid=%d\n", ok ? 1 : 0, dt.year, dt.month, dt.day,
                           dt.weekday, dt.valid ? 1 : 0);
        } else {
          logSerial.println("SETDATE bad args");
        }
      } else if (cmd == "CLOCK_CLEAR") {
        // Debug: put time() back to the unsynced state without touching the RTC,
        // so the "no 1970 history file" path can be exercised without a power
        // cycle. A software reset keeps the ESP32 RTC timer, so setting the RTC
        // to a pre-2020 date and rebooting does not clear time().
        timeval tv{};
        settimeofday(&tv, nullptr);
        logSerial.printf("CLOCK_CLEAR now=%lld\n", static_cast<long long>(time(nullptr)));
      } else if (cmd == "POMODORO_STATE") {
        // Debug: report the focus-timer state for device tests. state is the
        // PomodoroSession::State ordinal (0 Idle, 1 Work, 2 WorkDone, 3 Break,
        // 4 BreakDone).
        logSerial.printf("POMODORO_STATE state=%d paused=%d remaining=%u pending=%u\n",
                         static_cast<int>(POMODORO.state()), POMODORO.isPaused() ? 1 : 0,
                         static_cast<unsigned>(POMODORO.remainingMinutes()),
                         static_cast<unsigned>(POMODORO.pendingCount()));
      } else if (cmd == "POMODORO" || cmd.startsWith("POMODORO ")) {
        // Debug: start a session without the menu. Usage: CMD:POMODORO [workMin]
        // [breakMin] — defaults 1/1 so a full work->alert->break cycle can be
        // observed in about two minutes.
        String args = cmd.substring(8);
        args.trim();
        unsigned work = 1;
        unsigned brk = 1;
        if (args.length() > 0) {
          const int space = args.indexOf(' ');
          if (space < 0) {
            work = args.toInt();
          } else {
            work = args.substring(0, space).toInt();
            brk = args.substring(space + 1).toInt();
          }
          if (work == 0) work = 1;
          if (brk == 0) brk = 1;
        }
        POMODORO.start(static_cast<uint8_t>(work), static_cast<uint8_t>(brk));
        logSerial.printf("POMODORO started work=%u break=%u\n", work, brk);
      } else if (cmd == "WAKE") {
        // Debug: simulate a wake-word hit so the no-key voice capture path can
        // be exercised without speaking (same trigger as ESP-SR detection).
        WakeWordDetector::getInstance().suspend();
        const bool ok = activityManager.triggerWakeVoice();
        logSerial.printf("WAKE trigger %s\n", ok ? "accepted" : "rejected");
      } else if (cmd == "WAKE_STATUS") {
        auto& wd = WakeWordDetector::getInstance();
        logSerial.printf("WAKE ready=%d enabled=%d chunks=%lu\n", wd.isReady() ? 1 : 0, wakeWordEnabled ? 1 : 0,
                         static_cast<unsigned long>(wd.chunksProcessed()));
      } else if (cmd.startsWith("WAKE_FEED_BEGIN ")) {
        // Debug: inject 16 kHz mono PCM into MultiNet instead of the mic.
        // Usage: CMD:WAKE_FEED_BEGIN <samples>, then CMD:WAKE_FEED <hex> lines
        // (little-endian int16 bytes), then CMD:WAKE_FEED_END.
        const unsigned long samples = static_cast<unsigned long>(cmd.substring(16).toInt());
        const bool ok = samples > 0 && samples <= 16000UL * 30 && WakeWordDetector::getInstance().injectBegin(samples);
        logSerial.printf("WAKE_FEED_BEGIN %s (%lu samples)\n", ok ? "ready" : "rejected", samples);
      } else if (cmd.startsWith("WAKE_FEED ")) {
        const String hex = cmd.substring(10);
        const size_t n = hex.length();
        if (n == 0 || (n & 1) != 0 || n > 2048) {
          logSerial.println("WAKE_FEED rejected (bad hex length)");
        } else {
          int16_t samples[512];
          size_t count = 0;
          bool ok = true;
          for (size_t i = 0; i < n && ok; i += 4) {
            uint8_t bytes[2] = {0, 0};
            for (size_t b = 0; b < 2 && i + b * 2 + 1 < n; b++) {
              auto nib = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
              };
              const int hi = nib(hex[i + b * 2]);
              const int lo = nib(hex[i + b * 2 + 1]);
              if (hi < 0 || lo < 0) {
                ok = false;
                break;
              }
              bytes[b] = static_cast<uint8_t>((hi << 4) | lo);
            }
            if (!ok) break;
            samples[count++] =
                static_cast<int16_t>(static_cast<uint16_t>(bytes[0]) | (static_cast<uint16_t>(bytes[1]) << 8));
          }
          if (!ok || count == 0) {
            logSerial.println("WAKE_FEED rejected (bad hex)");
          } else if (!WakeWordDetector::getInstance().injectPcm(samples, count)) {
            logSerial.println("WAKE_FEED rejected (ring full or not armed)");
          } else {
            logSerial.printf("WAKE_FEED ok %u samples\n", static_cast<unsigned>(count));
          }
        }
      } else if (cmd == "WAKE_FEED_END") {
        WakeWordDetector::getInstance().injectEnd();
        logSerial.println("WAKE_FEED_END ok");
      } else if (cmd.startsWith("VOICE_TX ")) {
        // Debug: stand in for the STT step — sends `text` as one chat round
        // trip so the gateway's answer can be captured from serial without
        // speaking. Rejected while VoiceActivity is not current or is busy.
        String text = cmd.substring(9);
        text.trim();
        const bool accepted = activityManager.injectVoiceTranscript(text.c_str());
        logSerial.printf("VOICE_TX %s (%u bytes)\n", accepted ? "accepted" : "rejected",
                         static_cast<unsigned>(text.length()));
      } else if (cmd.startsWith("VOICE_RX_BUF ")) {
        // Buffered variant: the host sends the whole clip as fast as USB
        // allows, then the device replays it at real time (see vrxBuf above).
        const unsigned long samples = static_cast<unsigned long>(cmd.substring(13).toInt());
        if (samples == 0 || samples > 16000UL * 120) {
          logSerial.println("VOICE_RX_BUF rejected (samples out of range)");
        } else if (vrxBuf != nullptr || vrxReplayActive || voiceRxExpect > 0) {
          logSerial.println("VOICE_RX_BUF rejected (capture busy)");
        } else {
          const size_t bytes = static_cast<size_t>(samples) * 2;
          vrxBuf = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
          if (vrxBuf == nullptr) {
            logSerial.println("VOICE_RX_BUF rejected (PSRAM alloc failed)");
          } else if (!activityManager.injectAudioBegin()) {
            heap_caps_free(vrxBuf);
            vrxBuf = nullptr;
            logSerial.println("VOICE_RX_BUF rejected (no idle voice/meeting capture)");
          } else {
            vrxBufBytes = bytes;
            vrxBufPos = 0;
            vrxBufReady = false;
            vrxDirectRemaining = bytes;
            vrxDirectLastMs = millis();
            logSerial.printf("VOICE_RX_BUF ready %u bytes\n", static_cast<unsigned>(bytes));
          }
        }
      } else if (cmd.startsWith("VOICE_RX ")) {
        // Web-remote microphone: arm an external PCM capture, then stream
        // `samples` int16 samples (16 kHz mono) as raw binary, then VOICE_RX_END.
        const unsigned long samples = static_cast<unsigned long>(cmd.substring(9).toInt());
        if (samples == 0 || samples > 16000UL * 20) {
          logSerial.println("VOICE_RX rejected (samples out of range)");
        } else if (vrxRing == nullptr) {
          logSerial.println("VOICE_RX rejected (ring alloc failed)");
        } else if (!activityManager.injectAudioBegin()) {
          logSerial.println("VOICE_RX rejected (no idle voice/meeting capture)");
        } else {
          vrxHead = 0;
          vrxTail = 0;
          voiceRxExpect = static_cast<size_t>(samples) * 2;
          voiceRxLastMs = millis();
          logSerial.printf("VOICE_RX ready %lu bytes\n", samples * 2);
        }
      } else if (cmd == "VOICE_RX_END") {
        const bool ok = activityManager.injectAudioEnd();
        logSerial.printf("VOICE_RX_END %s\n", ok ? "accepted" : "rejected");
      } else if (cmd.startsWith("KEY ")) {
        // Debug: inject one synthetic press so device tests can drive the UI
        // without hands on the buttons. Same pipeline as the BLE page-turner
        // (InputManager::injectPressedEvents): pressed this frame, released on
        // the next update(), so wasReleased() consumers see a normal key.
        // The power key injects as a short tap: long-press sleep and the
        // POWER+DOWN screenshot combo need held frames, which one injected
        // press never lasts through — it reaches the reader's power branch
        // (short-press → SmartAsk menu) and nothing else.
        String key = cmd.substring(4);
        key.trim();
        const int buttonIndex = keyNameToIndex(key);
        if (buttonIndex >= 0) {
          gpio.injectPress(static_cast<uint8_t>(buttonIndex));
          logSerial.printf("KEY %s injected\n", key.c_str());
        } else {
          logSerial.printf("KEY %s unknown (back|ok|left|right|up|down|power)\n", key.c_str());
        }
      } else if (cmd.startsWith("KEYHOLD ")) {
        // Debug: hold an injected press for N ms so long-press and repeat
        // gesture paths can be tested without hands on the buttons.
        // Usage: CMD:KEYHOLD <key> <durationMs>  (duration defaults to 1000)
        String args = cmd.substring(8);
        args.trim();
        const int spaceIdx = args.indexOf(' ');
        const String key = spaceIdx > 0 ? args.substring(0, spaceIdx) : args;
        const unsigned long durationMs =
            spaceIdx > 0 ? static_cast<unsigned long>(args.substring(spaceIdx + 1).toInt()) : 1000UL;
        const int buttonIndex = keyNameToIndex(key);
        if (buttonIndex >= 0) {
          gpio.injectHold(static_cast<uint8_t>(buttonIndex), static_cast<uint32_t>(durationMs));
          logSerial.printf("KEYHOLD %s %lu ms injected\n", key.c_str(), durationMs);
        } else {
          logSerial.printf("KEYHOLD %s unknown (back|ok|left|right|up|down|power)\n", key.c_str());
        }
      }
    }
  }
  const unsigned long afterSerialMs = millis();

  // Check for any user activity (button press or release) or active background work
  static unsigned long lastActivityTime = millis();
  const bool anyButtonPressed = gpio.wasAnyPressed();
#if BOARD_HAS_TILT
  if (anyButtonPressed || gpio.wasAnyReleased() || TILT.hadActivity() || activityManager.preventAutoSleep()) {
#else
  if (anyButtonPressed || gpio.wasAnyReleased() || activityManager.preventAutoSleep()) {
#endif
    lastActivityTime = millis();         // Reset inactivity timer
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity
  }
  if (anyButtonPressed) {
    // Latency anchor: paired with [GFX] draw-end and [EPD] panel-done lines to
    // measure press -> pixels-settled on the device clock (test harness parses
    // serial.log for these three).
    LOG_INF("IN", "press edge @%lu", millis());

    // UI sound for this frame's press. Deliberately after the serial/BLE command
    // handling above so a synthetic press (CMD:KEY) goes through the same path
    // as a physical one. The reader owns its page-turn keys: those are played by
    // the reader when a page actually moves, so one press never rings twice.
    const bool pageTurnKey = gpio.wasPressed(HalGPIO::BTN_UP) || gpio.wasPressed(HalGPIO::BTN_DOWN) ||
                             gpio.wasPressed(HalGPIO::BTN_LEFT) || gpio.wasPressed(HalGPIO::BTN_RIGHT);
    UiSound::onButtonPress(pageTurnKey, activityManager.isTopReaderActivity());
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  if (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.isPressed(HalGPIO::BTN_DOWN)) {
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      {
        RenderLock lock;
        ScreenshotUtil::takeScreenshot(renderer);
      }
    }
    return;
  }
  if (screenshotComboActive) {
    if (gpio.isPressed(HalGPIO::BTN_POWER)) return;
    if (gpio.wasReleased(HalGPIO::BTN_POWER)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  // Idle Wi-Fi teardown: the network features arm this on entry and note their
  // progress; once they have all been quiet for a minute the radio is powered
  // down (and the gateway socket parked), so reading never keeps paying the
  // 160 MHz + ~38 KB residency a finished lookup left behind.
  WIFI_IDLE.poll();

  // Boards without a backup RTC (C61) lose wall-clock time on every boot/power
  // loss. Once the saved network comes up, seed the system clock once per
  // connection so the status-bar clock and calendar become valid immediately,
  // without waiting for a network feature to trigger SNTP on first use.
  {
    static bool clockSyncAttempted = false;
    const bool wifiUp = WiFi.status() == WL_CONNECTED;
    if (!wifiUp) {
      clockSyncAttempted = false;
    } else if (!clockSyncAttempted && halClock.hasTimeSource() && halClock.needsSync()) {
      clockSyncAttempted = true;
      LOG_INF("CLK", "Wi-Fi up; syncing clock via SNTP");
      if (halClock.syncFromNTP()) {
        if (!SETTINGS.clockHasBeenSynced) {
          SETTINGS.clockHasBeenSynced = 1;
          SETTINGS.saveToFile();
        }
      }
    }
  }

  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
  // A running focus countdown must not be preempted by the idle sleep timer:
  // the panel would go dark and the alert would never be seen. The power
  // button still sleeps (an explicit gesture), which ends the session.
  if (sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs && !POMODORO.blocksAutoSleep()) {
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
    enterDeepSleep(true);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  if (millis() >= allowSleepAt && !activityManager.suppressPowerSleep() && gpio.isPressed(HalGPIO::BTN_POWER) &&
      gpio.getPowerButtonHeldTime() > SETTINGS.getPowerButtonDuration()) {
    // If the screenshot combination is potentially being pressed, don't sleep
    if (gpio.isPressed(HalGPIO::BTN_DOWN)) {
      return;
    }
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // Single short press of the power key opens voice capture from any
  // wake-eligible screen. A long hold still sleeps (above). Screens that own
  // the microphone (voice, meeting, keyboard dictation, Wi-Fi selection) report
  // allowVoiceWake() false, and the screenshot combo (Power+Down) is handled
  // earlier, so those gestures keep their meaning.
  bool powerVoiceTriggered = false;
#if defined(ONEPAGE_S3) || defined(ONEPAGE_C61)
#if defined(ONEPAGE_S3)
  // On S3 the short power press is armed alongside the local wake word.
  const bool powerVoiceArmed = wakeWordEnabled;
#else
  // C61 has no local wake word (ESP-SR prebuilt libraries are S3-only), so the
  // power-key short press is the microphone voice entry point.
  const bool powerVoiceArmed = true;
#endif
  if (powerVoiceArmed && gpio.wasReleased(HalGPIO::BTN_POWER) && !activityManager.preventAutoUpdate() &&
      activityManager.allowVoiceWake() &&
      !(activityManager.isTopReaderActivity() && SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FOOTNOTES) &&
      gpio.getPowerButtonHeldTime() < SETTINGS.getPowerButtonDuration()) {
#if defined(ONEPAGE_S3)
    WakeWordDetector::getInstance().suspend();
#endif
    if (activityManager.triggerWakeVoice()) {
      powerVoiceTriggered = true;
      LOG_INF("WAKE", "power key short press; opening voice capture");
    }
  }
#if defined(ONEPAGE_S3)
  if (wakeWordEnabled && gpio.wasReleased(HalGPIO::BTN_POWER) && !powerVoiceTriggered) {
    LOG_INF("WAKE", "power release ignored: prevent=%d allow=%d topReader=%d shortPwr=%u held=%lu dur=%lu",
            activityManager.preventAutoUpdate() ? 1 : 0, activityManager.allowVoiceWake() ? 1 : 0,
            activityManager.isTopReaderActivity() ? 1 : 0, static_cast<unsigned>(SETTINGS.shortPwrBtn),
            gpio.getPowerButtonHeldTime(), SETTINGS.getPowerButtonDuration());
  }
#endif
#endif

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  if (!powerVoiceTriggered && SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
      mappedInputManager.wasReleased(MappedInputManager::Button::Power)) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    RenderLock lock;
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  if (gpio.wasUsbStateChanged()) {
    activityManager.requestUpdate();
  }

  const unsigned long activityStartTime = millis();
  activityManager.loop();
  const unsigned long activityDuration = millis() - activityStartTime;

  // Focus timer: advance the countdown and surface a finished phase. Pushing
  // here is safe — activityManager.loop() drains its pending actions before
  // returning, so the alert becomes current on the next iteration.
  const PomodoroSession::Event focusEvent = POMODORO.tick();
  if (focusEvent != PomodoroSession::Event::None) {
    activityManager.pushActivity(std::make_unique<PomodoroAlertActivity>(renderer, mappedInputManager, focusEvent));
  }

  // Digital-twin control plane. The socket is driven every pass (async), but
  // the state collector/executor run at a throttled cadence. Skipped entirely
  // while a live mic capture is holding the loop (preventAutoUpdate), so a
  // dial or render never starves the 8 ms I2S ring.
  const unsigned long beforeTwinMs = millis();
  unsigned long twinWsMs = 0;
  unsigned long twinPollMs = 0;
  if (twinConfigured && twinService != nullptr && !activityManager.preventAutoUpdate()) {
    const unsigned long tw0 = millis();
    twinClient.loop();
    const unsigned long now = millis();
    twinWsMs = now - tw0;
    if (now - lastTwinPollMs >= TWIN_POLL_MS) {
      lastTwinPollMs = now;
      twinService->poll(now);
      twinPollMs = millis() - now;
    }
  }
  const unsigned long beforeWakeMs = millis();

#if defined(ONEPAGE_S3)
  // Local wake word (ESP-SR MultiNet, "小白"): the detector task streams the
  // mic in the background; this loop only consumes its hit flag and suspends
  // it while another consumer (voice capture, meeting, playback screen) owns
  // the audio path. A hit opens the voice screen with capture already armed.
  if (wakeWordEnabled) {
    auto& wake = WakeWordDetector::getInstance();
    if (!activityManager.preventAutoUpdate() && activityManager.allowVoiceWake() && !wake.isAudioBusy()) {
      // Re-arm after a screen that needed the RAM (voice capture, audio/TTS
      // output, Wi-Fi selection, keyboard): end() freed the MultiNet model and
      // its task stack there. Defer the model load (~245 ms) while an activity
      // transition is queued so the target's onEnter/render is not delayed
      // behind a wake re-arm that the next loop iteration would immediately
      // tear down again (Voice / non-wake screen) or only need afterwards.
      if (!wake.isReady()) {
        if (!activityManager.hasPendingTransition() && wake.begin()) LOG_INF("WAKE", "detector re-armed");
      }
      wake.resume();
      if (wake.takeDetected()) {
        LOG_INF("WAKE", "wake word detected; opening voice capture");
        wake.suspend();
        if (!activityManager.triggerWakeVoice()) {
          LOG_INF("WAKE", "wake trigger rejected (activity busy)");
        }
      }
    } else if (wake.isReady()) {
      // Release the microphone and the model memory while another screen owns
      // the device. Internal DRAM is the constraint: the detector's task stack
      // and MultiNet data left too little contiguous heap for the 12 KB TTS
      // task, which made spoken replies fail.
      wake.suspend();
      wake.end();
    }
  }
#endif

  const unsigned long afterWakeMs = millis();
  const unsigned long loopDuration = afterWakeMs - loopStartTime;
  static unsigned long lastSlowLogMs = 0;
  if (loopDuration >= 60 && (lastSlowLogMs == 0 || afterWakeMs - lastSlowLogMs >= 150)) {
    lastSlowLogMs = afterWakeMs;
    LOG_INF("LOOP",
            "slow total=%lu input=%lu pre=%lu serial=%lu act=%lu actLoop=%lu twinWs=%lu twinPoll=%lu wake=%lu "
            "twinConn=%d",
            loopDuration, afterInputMs - loopStartTime, beforeSerialMs - afterInputMs, afterSerialMs - beforeSerialMs,
            beforeTwinMs - afterSerialMs, activityDuration, twinWsMs, twinPollMs, afterWakeMs - beforeWakeMs,
            twinClient.connected() ? 1 : 0);
  }
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (activityManager.skipLoopDelay()) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    yield();                             // Give FreeRTOS a chance to run tasks, but return immediately
  } else {
    if (millis() - lastActivityTime >= HalPowerManager::IDLE_POWER_SAVING_MS && !PreIndexer::getInstance().busy()) {
      // Inactive: drop the CPU frequency, which is where the power saving
      // actually comes from. The sleep used to be 50 ms here, which put up to
      // 50 ms between a key press and the gpio.update() that samples it — one
      // of the more visible menu lags — so it now matches the active branch.
      powerManager.setPowerSaving(true);
      delay(10);
    } else {
      // Short delay to prevent tight loop while still being responsive
      delay(10);
    }
  }
}
