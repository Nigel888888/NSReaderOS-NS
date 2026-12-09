#pragma once

#include <Arduino.h>
#include <BatteryMonitor.h>
#include <InputManager.h>
#include <Logging.h>
#include <freertos/semphr.h>

#include <cassert>

#include "HalGPIO.h"

class HalPowerManager;
extern HalPowerManager powerManager;  // Singleton

class HalPowerManager {
  int normalFreq = 0;  // MHz
  bool isLowPower = false;

  mutable int _batteryCachedPercent = 0;          // Last displayed battery percentage (0-100)
  mutable unsigned long _batteryLastPollMs = 0;   // Timestamp of last battery read in milliseconds
  mutable uint16_t _batteryRawPercent = 0;        // Last fused SOC before display calibration
  mutable bool _batteryRawValid = false;          // Whether _batteryRawPercent has been sampled
  mutable unsigned long _batteryLastRiseMs = 0;   // Timestamp of the last allowed SOC rebound

  enum LockMode { None, NormalSpeed };
  LockMode currentLockMode = None;
  SemaphoreHandle_t modeMutex = nullptr;  // Protect lock mode, clock transitions, and isLowPower

 public:
  // PowerButtonHeld: woken by the key, which is still down; the caller's own key
  // handling sees the rest of that press (Read Pico RickyOS).
  enum class LightSleepWakeReason : uint8_t { Timer, PowerButton, PowerButtonHeld, Failed };

#if BOARD_HAS_PSRAM
  static constexpr int LOW_POWER_FREQ = 80;  // MHz
#else
  static constexpr int LOW_POWER_FREQ = 10;  // MHz
#endif
  static constexpr unsigned long IDLE_POWER_SAVING_MS = 3000;  // ms
  static constexpr unsigned long BATTERY_POLL_MS = 1500;       // ms
  // The PMU SOC is not field-calibrated. Field logs showed 4.05 V reported as
  // 100%, while the voltage curve puts that cell near 90%; a 15-point allowance
  // was enough to hide that error. Keep a 5-point allowance for refresh sag,
  // but no longer let a 90%-voltage cell display a full battery.
  static constexpr uint8_t BATTERY_VOLTAGE_TOLERANCE_PCT = 5;
  // Discharge may drop immediately, but a rebound is paced so a stale PMU SOC
  // cannot turn a sagged 15% into 77% after an e-ink refresh. Active charging
  // is allowed to climb faster, but only on PMU state 2 (not FULL_INFERRED).
  static constexpr unsigned long BATTERY_RISE_IDLE_MS = 10000;
  static constexpr unsigned long BATTERY_RISE_CHARGING_MS = 2000;

  void begin();

  // Control CPU frequency for power saving
  void setPowerSaving(bool enabled);

  // Setup wake up GPIO and enter deep sleep
  // Should be called inside main loop() to handle the currentLockMode
  void startDeepSleep(HalGPIO& gpio) const;

  // True when this board can run a light-sleep cycle at all. Only the
  // runtime-selected X3 profiles and Read Pico have validated standby wake
  // wiring; every other target reports false. Read Pico's is valid whenever the
  // FCA9555 came up, and its wake set is armed in HalPowerManager.cpp (IOE INT#
  // GPIO41, low level) rather than from a GPIO power pin.
  bool canStandbyLightSleep(const HalGPIO& gpio) const;

  // Enter one light-sleep cycle. GPIO and timer wake sources are removed before returning.
  LightSleepWakeReason lightSleepFor(uint32_t seconds) const;

  // Standby's side-key bookkeeping (Read Pico). A Standby that is just opening forgets
  // the key events seen so far; main.cpp reports while it is judging a press, and
  // Standby does not light-sleep in the middle of one.
  static void beginStandbyKeyWatch();
  static void setSideKeyBusy(bool busy);
  static bool sideKeyBusy();

  // Get battery percentage (range 0-100)
  uint16_t getBatteryPercentage() const;

  // RAII helper class to manage power saving locks
  // Usage: create an instance of Lock in a scope to disable power saving, for example when running a task that needs
  // full performance. When the Lock instance is destroyed (goes out of scope), power saving will be re-enabled.
  class Lock {
    friend class HalPowerManager;
    bool valid = false;

   public:
    explicit Lock();
    ~Lock();

    // Non-copyable and non-movable
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    Lock(Lock&&) = delete;
    Lock& operator=(Lock&&) = delete;
  };
};
