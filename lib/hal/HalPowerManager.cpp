#include "HalPowerManager.h"

// Read Pico SOC is computed inside the PMU and is host-read-only; the display
// calibration offset is mirrored here by CrossPointSettings and applied at the
// single battery-percentage exit point. This header is dependency-free so the
// HAL translation unit does not need ArduinoJson. Relative path: hardware
// builds do not put src/ on the include path (only the simulator env does).
#include "../../src/BatteryCalibration.h"

#include <BoardConfig.h>
#if FREEINK_DEVICE_METALIO_EINK4
#include <MetalioEink4Board.h>
#endif
#if FREEINK_DEVICE_READPICO
#include <BoardReadPico.h>
#endif
#include <Logging.h>
#include <PowerManager.h>
#include <WiFi.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <soc/soc_caps.h>
#if FREEINK_DEVICE_READPICO
#include <esp_system.h>
#include <Preferences.h>
#endif

#include <atomic>
#include <cassert>

#include "StandbyDiag.h"

#if CONFIG_IDF_TARGET_ESP32C3 && FREEINK_CAP_BLE_HID_HOST
#include <BleKeyboardHost.h>
#endif

#include "HalGPIO.h"
#include "Waveshare397Power.h"

#if FREEINK_DEVICE_PAPERMONO
#include <M5Pm1.h>
#endif

HalPowerManager powerManager;  // Singleton instance

// GPIO13 is the existing Xteink C3 deep-sleep shutdown signal; the X3 profile
// also identifies it as the SD power rail. Its X4 hardware role is unverified.
// Other boards use it for unrelated signals, including X4 Pro display CS.
static constexpr gpio_num_t XTEINK_C3_GPIO13 = GPIO_NUM_13;

namespace {
#if FREEINK_DEVICE_READPICO
// NVS record survives the PMU cutting the host rail, unlike serial/RTC logs.
// Stage semantics:
//   1 full-off request issued, 2 full-off acknowledged, 3 full-off failed,
//   4 soft-sleep acknowledged, 5 handoff failed / host left idling.
constexpr char kPowerDiagNamespace[] = "pwrdiag";
constexpr uint32_t kPowerShutdownMagic = 0x4E535244;  // "NSRD"
constexpr uint32_t kShutdownRequested = 1;
constexpr uint32_t kFullOffAcknowledged = 2;
constexpr uint32_t kFullOffFailed = 3;
constexpr uint32_t kSoftSleepAcknowledged = 4;
constexpr uint32_t kShutdownHandoffFailed = 5;

void writePowerDiag(const uint32_t stage, const uint16_t mv, const uint16_t socPermille,
                    const uint8_t chargeState, const bool usbConnected) {
  Preferences prefs;
  if (!prefs.begin(kPowerDiagNamespace, false)) return;
  prefs.putUInt("magic", kPowerShutdownMagic);
  prefs.putUInt("stage", stage);
  prefs.putUInt("mv", mv);
  prefs.putUInt("soc", socPermille);
  prefs.putUInt("chg", chargeState);
  prefs.putUInt("usb", usbConnected ? 1U : 0U);
  prefs.putUInt("uptime", millis());
  prefs.end();
}

void logLastShutdownRecord() {
  Preferences prefs;
  // Read/write mode deliberately: the namespace does not exist on the first
  // boot after upgrading, and Preferences logs NOT_FOUND as an [E] line when
  // opened read-only. Opening writable creates the empty namespace silently.
  if (!prefs.begin(kPowerDiagNamespace, false)) return;
  const uint32_t magic = prefs.getUInt("magic", 0);
  if (magic == kPowerShutdownMagic) {
    const uint32_t stage = prefs.getUInt("stage", 0);
    const uint32_t mv = prefs.getUInt("mv", 0);
    const uint32_t soc = prefs.getUInt("soc", 0);
    const uint32_t chg = prefs.getUInt("chg", 0);
    const uint32_t usb = prefs.getUInt("usb", 0);
    const uint32_t uptime = prefs.getUInt("uptime", 0);
    const int resetReason = static_cast<int>(esp_reset_reason());
    LOG_INF("PWR",
            "Last shutdown diag: stage=%u mV=%u permille=%u chg=%u usb=%u uptime=%ums reset=%d",
            static_cast<unsigned>(stage), static_cast<unsigned>(mv), static_cast<unsigned>(soc),
            static_cast<unsigned>(chg), static_cast<unsigned>(usb), static_cast<unsigned>(uptime), resetReason);
    (void)stage;
    (void)mv;
    (void)soc;
    (void)chg;
    (void)usb;
    (void)uptime;
    (void)resetReason;
  }
  prefs.end();
}
#endif  // FREEINK_DEVICE_READPICO

#if !FREEINK_DEVICE_READPICO
struct StandbyRetention {
  int8_t pin;
  int activeLevel;
};

StandbyRetention standbyRetention() {
  const auto& board = BoardConfig::ACTIVE;
  switch (board.board) {
    case BoardConfig::Board::XteinkX4:
      return {board.power.latch0, HIGH};
    case BoardConfig::Board::XteinkX3:
    case BoardConfig::Board::XteinkX3Uc8279:
      return {board.sd.powerEnable, board.sd.powerActiveHigh ? HIGH : LOW};
    default:
      // All other profiles remain unvalidated.
      return {BoardConfig::PIN_UNASSIGNED, LOW};
  }
}
#endif  // !FREEINK_DEVICE_READPICO

#if FREEINK_DEVICE_READPICO
// Read Pico turns "off" through the CW32L010 PMU, not through the ESP: there is
// no ESP-side deep-sleep wake source on this board (the FCA9555 INT# on GPIO41
// and the CST836U INT# on GPIO43 are not RTC-capable pads, and the real wake
// events — PMU key, AC-in, RTC alarm — belong to the PMU; read-pico.md B9/B10).
// Installing this hook is what keeps freeink::PowerManager::deepSleep() from
// calling esp_deep_sleep_start() and stranding the chip with nothing able to
// wake it. Signature is void() while the board calls return bool, so the failure
// is logged here; a returned hook means the PMU never cut the rail, and the SDK
// then idles instead of sleeping.
void readPicoHostShutdown() {
  uint16_t pmuMv = 0;
  uint16_t pmuSocPermille = 0;
  uint8_t pmuChargeState = 0;
  const bool pmuValid = BoardReadPico::pmuBattery(pmuMv, pmuSocPermille, pmuChargeState);
  const bool usbConnected = gpio.isUsbConnected();
#if defined(RICKYOS_PRODUCT)
  const char* requestedMode = "PMU_REQUEST_OFF";
#else
  const char* requestedMode = "PMU_SOFT_SLEEP";
#endif
  (void)requestedMode;
  LOG_INF("PWR", "Shutdown handoff start: mode=%s pmu=%d mV=%u permille=%u chg=%u usb=%d", requestedMode,
          pmuValid ? 1 : 0, static_cast<unsigned>(pmuMv), static_cast<unsigned>(pmuSocPermille),
          static_cast<unsigned>(pmuChargeState), usbConnected ? 1 : 0);
  // Persist before touching the PMU: a successful power-off can cut the host rail
  // before the return value can be written or flushed to serial.
  writePowerDiag(kShutdownRequested, pmuMv, pmuSocPermille, pmuChargeState, usbConnected);

#ifdef RICKYOS_PRODUCT
  // RickyOS power-off is the real off (the reference firmware's APP_SLEEP_OFF): the
  // side key has to be held about a second to turn it back on. Soft sleep woke on a
  // short press, which RickyOS uses for Standby.
  if (BoardReadPico::pmuPowerOff()) {
    writePowerDiag(kFullOffAcknowledged, pmuMv, pmuSocPermille, pmuChargeState, usbConnected);
    LOG_INF("PWR", "PMU full power-off acknowledged");
    return;
  }
  writePowerDiag(kFullOffFailed, pmuMv, pmuSocPermille, pmuChargeState, usbConnected);
  LOG_ERR("PWR", "PMU power-off handoff failed; trying soft sleep");
  if (BoardReadPico::pmuSoftSleep()) {
    writePowerDiag(kSoftSleepAcknowledged, pmuMv, pmuSocPermille, pmuChargeState, usbConnected);
    LOG_INF("PWR", "PMU soft sleep acknowledged after full-off failure");
    return;
  }
#else
  // The sleep-screen path: HOST_SOFT_SLEEP asks the PMU to drop the host EN rail
  // (same endpoint as the reference firmware's APP_SLEEP_DEEP). It only accepts
  // the request from RUNNING, which it re-establishes internally.
  if (BoardReadPico::pmuSoftSleep()) {
    writePowerDiag(kSoftSleepAcknowledged, pmuMv, pmuSocPermille, pmuChargeState, usbConnected);
    LOG_INF("PWR", "PMU soft sleep acknowledged");
    return;
  }

  LOG_ERR("PWR", "PMU soft-sleep handoff failed; requesting a full power-off");
  if (BoardReadPico::pmuPowerOff()) {
    writePowerDiag(kFullOffAcknowledged, pmuMv, pmuSocPermille, pmuChargeState, usbConnected);
    LOG_INF("PWR", "PMU full power-off acknowledged after soft-sleep failure");
    return;
  }
  writePowerDiag(kFullOffFailed, pmuMv, pmuSocPermille, pmuChargeState, usbConnected);
#endif

  // Nothing else can turn this board off, and there is no wake source to arm, so
  // report it and let the SDK idle rather than entering a wake-less deep sleep.
  writePowerDiag(kShutdownHandoffFailed, pmuMv, pmuSocPermille, pmuChargeState, usbConnected);
  LOG_ERR("PWR", "PMU power-off handoff failed; no ESP wake source, idling");
}

// Read Pico light sleep: one LEVEL wake on the FCA9555 INT# (GPIO41, active-low)
// plus the timer, armed through the board-agnostic freeink::PowerManager
// primitives. GPIO41 is a plain digital pad with no RTC capability, which is
// exactly why this is a light-sleep source and can never be a deep-sleep one
// (read-pico.md B9; PowerManager.h isDeepSleepWakePin()).
//
// The accelerometer INT1 (GPIO1, wake-high) is deliberately NOT armed. The
// SC7A20H only asserts INT1 after AOI1/HPIS1 pickup-wake configuration, and
// nothing programs those registers: the SDK IMU exposes begin/read/sleep/wake
// only (Imu.h), CrossMux has no pickup-to-wake feature, and CTRL3 (INT1_CFG)
// stays 0, so INT1 can never assert. Arming a level trigger on a line nothing
// drives would be dead configuration pretending to be a wake source; the
// primitive takes the high mask whenever a pickup-wake feature lands.
// Newest PMU event id handled by the previous wake of this Standby; 0 until the first
// one (a Standby that is just opening). Events after it that are still queued when the
// next sleep starts are presses nobody saw: the clock redraw holds the main loop for
// about 3 s each minute, and a tap in that window used to be dropped by the drain.
uint16_t g_standbyKeyBoundary = 0;
std::atomic<bool> g_sideKeyBusy{false};

HalPowerManager::LightSleepWakeReason lightSleepReadPico(const uint32_t seconds) {
  using LightSleepWakeReason = HalPowerManager::LightSleepWakeReason;
  constexpr uint64_t kIoeIntMask = 1ULL << READPICO_IOE_INT;
  // The PMU raises BATTERY_SAMPLE_READY every 30 s. That is a real expander
  // interrupt, but it is not user input. Returning to Standby for every sample
  // kept the host awake for the resleep delay, so re-arm the remaining sleep
  // here instead. Cap the loop so a stuck line cannot spin forever.
  // A 15 min Standby window contains about 30 PMU battery samples. Let the HAL
  // absorb them without returning to the app loop; the loop count is still a
  // hard bound so a stuck INT# line cannot spin forever.
  constexpr uint8_t kMaxNonKeyResleeps = 32;

  if (seconds == 0) {
    LOG_ERR("PWR", "Invalid light-sleep request: seconds=0");
    return LightSleepWakeReason::Failed;
  }
  if (!BoardReadPico::ready()) {
    // Without the expander the INT# net has no driver and no reader, so there is
    // no wake source to arm and no way to attribute a wake.
    LOG_ERR("PWR", "FCA9555 is not up; no light-sleep wake source available");
    return LightSleepWakeReason::Failed;
  }

#ifdef RICKYOS_PRODUCT
  const unsigned long sleepStart = millis();
#endif
  uint32_t remaining = seconds;

  for (uint8_t cycle = 0; cycle < kMaxNonKeyResleeps; ++cycle) {
    bool keyDown = false;
    uint16_t lastIdBeforeSleep = 0;

    // Release a pending assertion first: the expander's INT# is open-drain and
    // NOT latched, and reading its Input register is what releases it. Leaving
    // a stale low on the line would end the sleep immediately.
#ifdef RICKYOS_PRODUCT
    // Presses so far were already read as key levels; drop their PMU events so
    // its interrupt line releases and the next press changes INT# again. Left
    // queued, the full FIFO holds that line and no press can end the sleep.
    const uint16_t boundary = g_standbyKeyBoundary;
    const bool queuedPress = BoardReadPico::takePmuKeyPress(keyDown, boundary);
    lastIdBeforeSleep = BoardReadPico::pmuLastEventId();
    STANDBY_DIAG("pre-sleep %us: drained press=%d keyDown=%d int=%d lastId=%u boundary=%u",
                 static_cast<unsigned>(remaining), queuedPress, keyDown, BoardReadPico::ioeIntAsserted(),
                 lastIdBeforeSleep, boundary);
    g_standbyKeyBoundary = lastIdBeforeSleep;
    if (boundary != 0 && (queuedPress || keyDown)) {
      // A press since the last wake that the main loop never judged: answer it now.
      return keyDown ? LightSleepWakeReason::PowerButtonHeld : LightSleepWakeReason::PowerButton;
    }
#endif
    BoardReadPico::clearIoeInt();

    if (!freeink::PowerManager::armLightSleepWakeupLevels(kIoeIntMask, 0)) {
      LOG_ERR("PWR", "Failed to arm the GPIO%d light-sleep wake", READPICO_IOE_INT);
      return LightSleepWakeReason::Failed;
    }
    const esp_err_t timerError = esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(remaining) * 1000000ULL);
    if (timerError != ESP_OK) {
      freeink::PowerManager::clearLightSleepWakeup(kIoeIntMask);
      LOG_ERR("PWR", "Failed to arm the light-sleep timer: %d", static_cast<int>(timerError));
      return LightSleepWakeReason::Failed;
    }

    const esp_err_t sleepError = esp_light_sleep_start();
    const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    freeink::PowerManager::clearLightSleepWakeup(kIoeIntMask);
    const esp_err_t timerCleanupError = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);

    if (sleepError != ESP_OK) {
      LOG_ERR("PWR", "Light sleep failed: %d", static_cast<int>(sleepError));
      return LightSleepWakeReason::Failed;
    }
    if (timerCleanupError != ESP_OK) {
      LOG_ERR("PWR", "Failed to clean up the light-sleep timer: %d", static_cast<int>(timerCleanupError));
      return LightSleepWakeReason::Failed;
    }

#ifdef RICKYOS_PRODUCT
    // The PMU's key event is authoritative, whatever ended the sleep: a press can
    // also land just before a timer wake (read_pico main/sleep.c does the same).
    const bool wakePress = BoardReadPico::takePmuKeyPress(keyDown, lastIdBeforeSleep);
    STANDBY_DIAG("woke cause=%d press=%d keyDown=%d lastId=%u type=%u", static_cast<int>(cause), wakePress, keyDown,
                 BoardReadPico::pmuLastEventId(), BoardReadPico::pmuLastEventType());
    if (wakePress && keyDown) {
      // Still down as the sleep ends: main.cpp's 50 ms key poll tells a tap from a
      // hold, but a quick tap can be over before it looks, and then nothing ended
      // Standby (device: a second press was needed). Watch the key here briefly.
      constexpr unsigned long kTapWindowMs = 500;
      const unsigned long watchStart = millis();
      while (keyDown && millis() - watchStart < kTapWindowMs) {
        delay(20);
        (void)BoardReadPico::takePmuKeyPress(keyDown, BoardReadPico::pmuLastEventId());
      }
      STANDBY_DIAG("wake key %s after %lums", keyDown ? "held" : "released", millis() - watchStart);
    }
    g_standbyKeyBoundary = BoardReadPico::pmuLastEventId();
    if (g_standbyKeyBoundary == 0) g_standbyKeyBoundary = 1;  // 0 means "no wake yet"
    if (wakePress) {
      return keyDown ? LightSleepWakeReason::PowerButtonHeld : LightSleepWakeReason::PowerButton;
    }
    if (cause == ESP_SLEEP_WAKEUP_GPIO) {
      // PMU battery sample / charger / card detect: not user input. Sleep for
      // the rest of the original window without waking Standby's main loop.
      const unsigned long elapsed = millis() - sleepStart;
      if (elapsed < seconds) {
        remaining = seconds - static_cast<uint32_t>(elapsed);
        if (remaining == 0) remaining = 1;
        STANDBY_DIAG("non-key expander wake, resleep %us", static_cast<unsigned>(remaining));
        continue;
      }
      return LightSleepWakeReason::Timer;
    }
#endif
    switch (cause) {
      case ESP_SLEEP_WAKEUP_TIMER:
        return LightSleepWakeReason::Timer;
      case ESP_SLEEP_WAKEUP_GPIO:
        // The armed line is the expander INT#, i.e. the PMU's own interrupt (power
        // key, AC-in, RTC alarm) or another expander input change. On non-product
        // builds there is no PMU key boundary, so preserve the old behaviour.
        return LightSleepWakeReason::PowerButton;
      default:
        LOG_ERR("PWR", "Unexpected light-sleep wake cause: %d", static_cast<int>(cause));
        return LightSleepWakeReason::Failed;
    }
  }

  LOG_ERR("PWR", "Too many non-key light-sleep wakeups; yielding to Standby");
  return LightSleepWakeReason::Failed;
}
#endif  // FREEINK_DEVICE_READPICO
}  // namespace

void HalPowerManager::begin() {
#if FREEINK_DEVICE_READPICO
  // Board-owned shutdown path, installed once the board is up (HalGPIO::begin()
  // ran before this). Every other target leaves the hook unset and keeps the
  // existing esp_deep_sleep_start() behaviour byte-for-byte.
  freeink::PowerManager::setHostShutdownHook(&readPicoHostShutdown);
  logLastShutdownRecord();
#endif
#if FREEINK_DEVICE_WAVESHARE_EPAPER_397
  if (!Waveshare397Power::begin()) LOG_ERR("PWR", "AXP2101 initialization failed");
#endif
  if (BoardConfig::ACTIVE.batteryAdc >= 0) {
    pinMode(BoardConfig::ACTIVE.batteryAdc, INPUT);
  }
  normalFreq = getCpuFrequencyMhz();
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
}

void HalPowerManager::setPowerSaving(bool enabled) {
#if FREEINK_DEVICE_MURPHY_M4
  // Hardware validation found FT6336U touch unreliable after runtime CPU clock
  // changes. The main loop still uses its 50 ms idle delay on this target.
  (void)enabled;
  return;
#else
  if (normalFreq <= 0) {
    return;  // invalid state
  }

  auto wifiMode = WiFi.getMode();
  if (wifiMode != WIFI_MODE_NULL) {
    // Wifi is active, force disabling power saving
    enabled = false;
  }
#if CONFIG_IDF_TARGET_ESP32C3 && FREEINK_CAP_BLE_HID_HOST
  // Manual 10 MHz downclocking bypasses the controller's IDF power locks.
  // Protect the entire host lifetime, including scans and reconnect attempts.
  if (BleHid.isRunning()) enabled = false;
#endif

  // Serialize the entire clock transition: Arduino's APB callbacks retain SPI
  // locks between BEFORE/AFTER, so concurrent frequency changes can deadlock.
  xSemaphoreTake(modeMutex, portMAX_DELAY);
  const bool targetLowPower = enabled && currentLockMode == None;
  if (isLowPower != targetLowPower) {
    const int targetFrequency = targetLowPower ? LOW_POWER_FREQ : normalFreq;
    if (setCpuFrequencyMhz(targetFrequency)) {
      isLowPower = targetLowPower;
      LOG_DBG("PWR", "CPU frequency now %u MHz", getCpuFrequencyMhz());
    } else {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", targetFrequency);
    }
  }

  xSemaphoreGive(modeMutex);
#endif
}

void HalPowerManager::startDeepSleep(HalGPIO& gpio) const {
#if FREEINK_DEVICE_WAVESHARE_EPAPER_397
  Waveshare397Power::waitForPowerButtonRelease();
#endif
#if defined(ENABLE_SERIAL_LOG) && !FREEINK_DEVICE_METALIO_EINK4 && !FREEINK_DEVICE_READPICO
  // Tear down HWCDC so the host sees a clean disconnect and the peripheral
  // doesn't hold power domains that interfere with USB-powered GPIO wake.
  // logSerial is the raw HWCDC reference; Serial is the MySerialImpl proxy
  // (which doesn't expose end()).
  //
  // Metalio and Read Pico are excluded because neither has a USB-powered GPIO
  // wake to protect: their "off" is a board-owned shutdown (M5PM1 / the CW32L010
  // PMU) that drops the rail, and tearing HWCDC down first would swallow the very
  // handoff diagnostics those boards need when the shutdown fails.
  logSerial.end();
#endif

#if !SOC_PM_SUPPORT_EXT1_WAKEUP
  if (gpio.isXteinkDevice()) {
    // Keep the existing GPIO13 deep-sleep shutdown behavior unchanged while
    // its exact X4 hardware role remains unverified (the SDK still handles wake).
    // Release any surviving pad hold first: hold_en survives deep sleep via
    // the SDK's deepSleep() (esp_sleep_config_gpio_isolate +
    // gpio_deep_sleep_hold_en), and a held pad silently ignores the drive.
    gpio_hold_dis(XTEINK_C3_GPIO13);
    gpio_set_direction(XTEINK_C3_GPIO13, GPIO_MODE_OUTPUT);
    gpio_set_level(XTEINK_C3_GPIO13, 0);
    gpio_hold_en(XTEINK_C3_GPIO13);
  }
#endif

  // Hold every configured power-latch pin HIGH through deep sleep. These are
  // keep-alive enables (the X4 Pro's master peripheral rail on GPIO1, the
  // Sticky's PWR_HOLD/PWR_LOCK): deepSleep() isolates all pads
  // (esp_sleep_config_gpio_isolate), so a latch without an armed hold loses its
  // output driver and floats — on the X4 Pro the latch drops as soon as
  // external power leaves (serial/pogo adapter unplugged), and the next power-
  // button press cold-boots instead of fast-waking. holdPowerRails() asserted
  // the latches at boot but arms no sleep hold; arm it here instead. Skips
  // XTEINK_C3_GPIO13: it IS power.latch0 on the C3 Xteink boards, where the
  // block above drives it LOW on purpose (battery power-off).
  for (const int8_t pin : {BoardConfig::ACTIVE.power.latch0, BoardConfig::ACTIVE.power.latch1}) {
    if (pin < 0 || static_cast<gpio_num_t>(pin) == XTEINK_C3_GPIO13) continue;
    const auto g = static_cast<gpio_num_t>(pin);
    // Release any surviving pad hold first: a held pad silently ignores the
    // drive below (same trap as the GPIO13 block above).
    gpio_hold_dis(g);
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);
    gpio_hold_en(g);
  }

  // Cut the gated peripheral rails (touch/SD/EPD on boards like the Sticky) and
  // hold the enables off through deep sleep — otherwise the GT911 and SD card
  // stay powered all through "off" and drain the battery. No-op on boards with
  // no switched rails (X4/X3). Trade-off: no touch-to-wake; wake is the power
  // button. Must run after display.deepSleep() so the panel controller gets its
  // deep-sleep command while its rail is still up (enterDeepSleep() in main.cpp
  // guarantees that ordering).
  gpio.prepareForDeepSleep();
#if FREEINK_DEVICE_METALIO_EINK4
  // Keep USB diagnostics available if external power prevents the hardware cut.
  freeink::metalio::shutdown();
#else
  freeink::PowerManager::powerDownRailsForSleep();

#if FREEINK_DEVICE_WAVESHARE_EPAPER_397
  if (Waveshare397Power::shutdown()) {
    delay(500);  // Battery power normally disappears before this returns.
  } else {
    LOG_ERR("PWR", "AXP2101 shutdown failed; falling back to ESP deep sleep");
  }
  // A failed PMIC shutdown still needs a usable wake source. GPIO5 is the
  // confirm key at runtime; it is also the fallback when USB keeps the MCU on.
  constexpr int8_t FALLBACK_WAKE_PIN = 5;
  pinMode(FALLBACK_WAKE_PIN, INPUT_PULLUP);
  while (digitalRead(FALLBACK_WAKE_PIN) == LOW) delay(50);
  freeink::PowerManager::armWakeOnPins(1ULL << FALLBACK_WAKE_PIN, true);
  freeink::PowerManager::deepSleep();
#elif FREEINK_DEVICE_PAPERMONO
  // Its power button is behind the M5PM1 PMIC rather than an ESP GPIO, so
  // normal GPIO deep sleep would have no wake source. Ask the PMIC to shut the
  // device down; a button click then restarts it through a cold boot.
  if (freeink::m5pm1::requestShutdown()) {
    delay(1000);  // allow the PMIC firmware time to drop power
  }
#endif

#if !FREEINK_DEVICE_WAVESHARE_EPAPER_397
  // Waits for the power button to be physically released (so holding it doesn't
  // immediately wake the device again), then arms the wake source and sleeps.
  freeink::PowerManager::deepSleepUntilPowerButton();
#endif
#endif
}

void HalPowerManager::beginStandbyKeyWatch() {
#if FREEINK_DEVICE_READPICO
  g_standbyKeyBoundary = 0;
#endif
}

void HalPowerManager::setSideKeyBusy(const bool busy) {
#if FREEINK_DEVICE_READPICO
  g_sideKeyBusy.store(busy, std::memory_order_relaxed);
#else
  (void)busy;
#endif
}

bool HalPowerManager::sideKeyBusy() {
#if FREEINK_DEVICE_READPICO
  return g_sideKeyBusy.load(std::memory_order_relaxed);
#else
  return false;
#endif
}

bool HalPowerManager::canStandbyLightSleep(const HalGPIO& gpio) const {
#if FREEINK_DEVICE_READPICO
  // The power key is PMU-owned and has no GPIO, so the generic
  // powerPin/retention test below can never pass here. What this board has is a
  // LEVEL wake on the FCA9555 INT# (GPIO41) plus the sleep timer, and the
  // expander must have come up for that line to mean anything: without it the
  // INT# net is just a floating input and a wake could never be attributed.
  (void)gpio;
  // Not while main.cpp is still judging a side-key press: sleeping then left the
  // answer (leave Standby) waiting for the next wake.
  return BoardReadPico::ready() && !g_sideKeyBusy.load(std::memory_order_relaxed);
#else
  return gpio.isXteinkDevice() && BoardConfig::ACTIVE.input.power >= 0 && standbyRetention().pin >= 0;
#endif
}

HalPowerManager::LightSleepWakeReason HalPowerManager::lightSleepFor(const uint32_t seconds) const {
#if FREEINK_DEVICE_READPICO
  // Read Pico: no GPIO power key, no standby retention rail. The wake set is the
  // FCA9555 INT# (GPIO41) on the LOW level plus the timer, wired through the new
  // freeink::PowerManager light-sleep primitives. GPIO41 is NOT RTC-capable on
  // the S3, so it can only ever be a light-sleep source — never an ext1/deep-sleep
  // one (read-pico.md B9) — and the CST836U INT# (GPIO43) is deliberately NOT
  // armed: the reference firmware wakes on GPIO41 only, so a touch cannot wake
  // this board from light sleep. GPIO43 could technically be a light-sleep source
  // but nothing verifies that the CST836U holds INT# quiet while unread; leaving
  // it unarmed matches the verified behaviour instead of guessing.
  return lightSleepReadPico(seconds);
#else
  const int8_t powerPin = BoardConfig::ACTIVE.input.power;
  const StandbyRetention retention = standbyRetention();
  if (seconds == 0 || powerPin < 0 || retention.pin < 0) {
    LOG_ERR("PWR", "Invalid light-sleep request: seconds=%u powerPin=%d retentionPin=%d",
            static_cast<unsigned>(seconds), powerPin, retention.pin);
    return LightSleepWakeReason::Failed;
  }

  const bool activeHigh = BoardConfig::ACTIVE.input.powerActiveHigh;
  pinMode(powerPin, activeHigh ? INPUT_PULLDOWN : INPUT_PULLUP);
  if (digitalRead(powerPin) == (activeHigh ? HIGH : LOW)) {
    freeink::PowerManager::waitForPowerButtonRelease();
    return LightSleepWakeReason::PowerButton;
  }

  const gpio_num_t retentionPin = static_cast<gpio_num_t>(retention.pin);
  const auto cleanupLightSleep = [&] {
    esp_err_t cleanupError = gpio_wakeup_disable(static_cast<gpio_num_t>(powerPin));
    const auto keepFirstError = [&](const esp_err_t current) {
      if (cleanupError == ESP_OK && current != ESP_OK) cleanupError = current;
    };
    keepFirstError(gpio_set_intr_type(static_cast<gpio_num_t>(powerPin), GPIO_INTR_DISABLE));
    keepFirstError(esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO));
    keepFirstError(esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER));
    keepFirstError(gpio_sleep_sel_en(retentionPin));
    return cleanupError;
  };

  // ESP32-C3 isolates ordinary GPIOs in light sleep. Keep the X3 SD rail or
  // X4 battery latch actively driven instead of allowing GPIO13 to float.
  esp_err_t error = gpio_set_level(retentionPin, retention.activeLevel);
  if (error == ESP_OK) error = gpio_set_direction(retentionPin, GPIO_MODE_OUTPUT);
  if (error == ESP_OK) error = gpio_sleep_sel_dis(retentionPin);
  if (error == ESP_OK)
    error =
        gpio_wakeup_enable(static_cast<gpio_num_t>(powerPin), activeHigh ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL);
  if (error == ESP_OK) error = esp_sleep_enable_gpio_wakeup();
  if (error == ESP_OK) error = esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(seconds) * 1000000ULL);
  if (error != ESP_OK) {
    const esp_err_t cleanupError = cleanupLightSleep();
    LOG_ERR("PWR", "Failed to configure light sleep: %d", static_cast<int>(error));
    if (cleanupError != ESP_OK) LOG_ERR("PWR", "Failed to clean up light sleep: %d", static_cast<int>(cleanupError));
    return LightSleepWakeReason::Failed;
  }

  error = esp_light_sleep_start();
  const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  const esp_err_t cleanupError = cleanupLightSleep();
  if (cause == ESP_SLEEP_WAKEUP_GPIO) freeink::PowerManager::waitForPowerButtonRelease();
  if (error != ESP_OK) {
    LOG_ERR("PWR", "Light sleep failed: %d", static_cast<int>(error));
    return LightSleepWakeReason::Failed;
  }
  if (cleanupError != ESP_OK) {
    LOG_ERR("PWR", "Failed to clean up light sleep: %d", static_cast<int>(cleanupError));
    return LightSleepWakeReason::Failed;
  }

  switch (cause) {
    case ESP_SLEEP_WAKEUP_TIMER:
      return LightSleepWakeReason::Timer;
    case ESP_SLEEP_WAKEUP_GPIO:
      return LightSleepWakeReason::PowerButton;
    default:
      LOG_ERR("PWR", "Unexpected light-sleep wake cause: %d", static_cast<int>(cause));
      return LightSleepWakeReason::Failed;
  }
#endif  // FREEINK_DEVICE_READPICO
}

uint16_t HalPowerManager::getBatteryPercentage() const {
#if FREEINK_DEVICE_WAVESHARE_EPAPER_397
  const unsigned long now = millis();
  if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) return _batteryCachedPercent;
  _batteryLastPollMs = now;
  uint16_t percent = 0;
  if (Waveshare397Power::readBatteryPercentage(percent)) _batteryCachedPercent = percent;
  return _batteryCachedPercent;
#endif

  static const BatteryMonitor battery;
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    const unsigned long now = millis();
    if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
      return _batteryCachedPercent;
    }

    _batteryLastPollMs = now;
    const BatteryMonitor::Status status = battery.readStatus();
    if (!status.percentageKnown && !status.millivoltsKnown) {
      return _batteryCachedPercent;
    }

    // PMU SOC is the primary source; use the same 1S voltage curve as the ADC
    // backend when the PMU reports SOC unknown.
    const uint16_t history = _batteryRawValid ? _batteryRawPercent : 101;
    const uint16_t reportedSoc = status.percentageKnown ? status.percentage : 0;
    uint16_t raw = status.percentageKnown
                       ? status.percentage
                       : BatteryMonitor::percentageFromMillivolts(status.millivolts, history);
    const bool statusCharging = status.chargingKnown && status.charging;

    // Read the PMU charge byte directly. BatteryMonitor maps FULL_INFERRED (3)
    // to charging, but that state has been observed while running from the
    // cell; only CHARGING (2) is accepted as active charging here.
    bool pmuRawValid = false;
#if FREEINK_DEVICE_READPICO
    uint16_t pmuMv = 0;
    uint16_t pmuSocPermille = 0;
    uint8_t pmuChargeState = 0;
    pmuRawValid = BoardReadPico::pmuBattery(pmuMv, pmuSocPermille, pmuChargeState);
#endif
    const bool activeCharging = pmuRawValid ? (pmuChargeState == 2) : statusCharging;

    // A PMU that has drifted high must not keep showing 70% while the cell is
    // already near empty. Cap the displayed SOC by the voltage-derived level
    // on every sample. A transient low-voltage sag during an e-ink refresh
    // must not be able to unlock a stale, much higher SOC afterwards.
    uint16_t voltageLevel = 0;
    if (status.millivoltsKnown) {
      voltageLevel = BatteryMonitor::percentageFromMillivolts(status.millivolts, history);
      const uint16_t allowed =
          voltageLevel > 100 - BATTERY_VOLTAGE_TOLERANCE_PCT
              ? static_cast<uint16_t>(100)
              : static_cast<uint16_t>(voltageLevel + BATTERY_VOLTAGE_TOLERANCE_PCT);
      if (raw > allowed) raw = allowed;
    }

    // The displayed level may drop immediately. A rebound is paced and limited
    // to one point per step: 15% -> 77% is no longer a single accepted sample,
    // even when the PMU claims it is charging. Active charging (state 2) is
    // allowed to climb every 2 s; all other recoveries need 10 s per point.
    if (_batteryRawValid && raw > _batteryRawPercent) {
      const unsigned long riseInterval =
          activeCharging ? BATTERY_RISE_CHARGING_MS : BATTERY_RISE_IDLE_MS;
      if (_batteryLastRiseMs == 0 || (now - _batteryLastRiseMs) >= riseInterval) {
        uint16_t next = static_cast<uint16_t>(_batteryRawPercent + 1);
        if (next > 100) next = 100;
        raw = next;
        _batteryLastRiseMs = now;
      } else {
        raw = _batteryRawPercent;
      }
    } else if (_batteryRawValid && raw < _batteryRawPercent) {
      // A real drop cancels any pending rebound credit.
      _batteryLastRiseMs = now;
    }

    _batteryRawPercent = raw;
    _batteryRawValid = true;
    // Apply the display offset to the *fused* reading, never to the cached
    // value (which would compound the correction on every poll).
    _batteryCachedPercent = BatteryCalibration::apply(raw);

    // Periodic raw telemetry is invaluable for distinguishing "cell voltage
    // recovered" from "PMU charge state lied". Keep it low-rate so it does
    // not become another source of standby drain.
    static unsigned long lastBatteryDiagMs = 0;
    static uint16_t lastLoggedPercent = 101;
    const bool jumped = lastLoggedPercent <= 100 && _batteryCachedPercent > lastLoggedPercent + 15;
    if (lastBatteryDiagMs == 0 || jumped || (now - lastBatteryDiagMs) >= 30000UL) {
      lastBatteryDiagMs = now;
#if FREEINK_DEVICE_READPICO
      LOG_INF("PWR",
              "BAT diag pmu=%d mV=%u permille=%u chg=%u soc=%u voltLvl=%u fused=%u shown=%u charge=%d/%d",
              pmuRawValid ? 1 : 0,
              static_cast<unsigned>(pmuMv),
              static_cast<unsigned>(pmuSocPermille),
              static_cast<unsigned>(pmuChargeState),
              static_cast<unsigned>(reportedSoc),
              static_cast<unsigned>(voltageLevel),
              static_cast<unsigned>(raw),
              static_cast<unsigned>(_batteryCachedPercent),
              statusCharging ? 1 : 0,
              activeCharging ? 1 : 0);
#else
      LOG_INF("PWR",
              "BAT diag soc=%u voltLvl=%u fused=%u shown=%u charge=%d/%d",
              static_cast<unsigned>(reportedSoc),
              static_cast<unsigned>(voltageLevel),
              static_cast<unsigned>(raw),
              static_cast<unsigned>(_batteryCachedPercent),
              statusCharging ? 1 : 0,
              activeCharging ? 1 : 0);
#endif
      lastLoggedPercent = _batteryCachedPercent;
    }
    return _batteryCachedPercent;
  }

  // smooth the battery %.
  if (_batteryCachedPercent == 0) {
    _batteryCachedPercent = 10 * battery.readPercentage();
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + battery.readPercentage() * 10) / 10;
  }
  return _batteryCachedPercent / 10;
}

HalPowerManager::Lock::Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  // Current limitation: only one lock at a time
  if (powerManager.currentLockMode != None) {
    LOG_ERR("PWR", "Lock already held, ignore");
    valid = false;
  } else {
    powerManager.currentLockMode = NormalSpeed;
    valid = true;
  }
  xSemaphoreGive(powerManager.modeMutex);
  if (valid) {
    // Immediately restore normal CPU frequency if currently in low-power mode
    powerManager.setPowerSaving(false);
  }
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  if (valid) {
    powerManager.currentLockMode = None;
  }
  xSemaphoreGive(powerManager.modeMutex);
}
