#pragma once

#include <cstdint>

// Shared time helpers used by Standby and its faces.
namespace standby_time {

// The picture-only standby face has no per-minute work. Waiting 35 s before the
// first light sleep kept the host awake for 27 extra seconds on every entry;
// 8 s is enough for the initial frame to land and for a deliberate key press to
// be answered before the panel goes quiet.
constexpr uint32_t kLightSleepIdleMs = 8000u;
// Fallback after a wake that was neither the key nor the timer. The PMU raises
// BATTERY_SAMPLE_READY (0x11) every 30 s and has no command to mask it; the HAL
// now re-arms the remaining light sleep inside lightSleepReadPico(), so this
// 500 ms pause is only reached when that resleep loop gives up.
constexpr uint32_t kResleepAfterOtherWakeMs = 500u;

bool isSynced();

bool shouldLightSleep(uint32_t idleMs, bool syncActive, bool wifiActive, bool usbConnected, bool hardwareAllowed);

// Use the trustworthy wall clock when available. Before sync, tick forward
// from a plausible fallback time anchored at fallbackStartMs.
void getNowHHMM(uint32_t fallbackStartMs, unsigned& hh, unsigned& mm);

uint32_t getMinuteTick(uint32_t fallbackStartMs);

uint8_t getTenMinuteBucket(uint32_t fallbackStartMs);

bool didTenMinuteBucketChange(int16_t previousBucket, uint8_t currentBucket);

}  // namespace standby_time
