#include "ActivityManager.h"

#include <BoardConfig.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <Memory.h>
#include <VectorFontSupport.h>

#include <algorithm>

#include "CrossPointSettings.h"
#include "OpdsServerStore.h"
#ifndef RICKYOS_PRODUCT
#include "apps/2048/Game2048Activity.h"
#include "apps/avatar/UglyAvatarActivity.h"
#include "apps/buddy/BuddyActivity.h"
#include "apps/minesweeper/MinesweeperMenuActivity.h"
#include "apps/pixel-switch/PixelSwitchActivity.h"
#include "apps/sokoban/SokobanGameActivity.h"
#include "apps/sudoku/SudokuMenuActivity.h"
#include "apps/woodfish/WoodfishActivity.h"
#ifdef ENABLE_CHINESE_VERSION
#include "apps/chinese-chess/ChineseChessMenuActivity.h"
#endif
#endif
#include "apps/AppsMenuActivity.h"
#include "apps/airpage/AirPageActivity.h"
#include "apps/QuotesActivity.h"
#include "apps/VocabularyActivity.h"
#include "apps/RssActivity.h"
#include "apps/AgendaActivity.h"
#include "apps/calculator/CalculatorActivity.h"
#include "apps/weather/WeatherActivity.h"
#include "components/SubpageLayout.h"
#ifdef ENABLE_CHINESE_VERSION
#include "apps/weread/WeReadActivity.h"
#endif
#ifndef RICKYOS_PRODUCT
// RickyOS replaces the stock reading-stats suite with one page; leaving these out
// lets the linker drop about 50 KB of pages nothing on RickyOS can reach.
#include "apps/reading-stats/ReadingStatsActivity.h"
#include "apps/reading-stats/ReadingStatsMenuActivity.h"
#endif
#include "apps/standby/StandbyActivity.h"
#ifdef RICKYOS_PRODUCT
#include "apps/nutstore/NutstoreBrowserActivity.h"
#include "apps/reading-stats/RickyReadingStatsActivity.h"
#include "apps/standby/RickyStandbySettingsActivity.h"
#endif
#include "settings/NutstoreConfigActivity.h"
#include "boot_sleep/BootActivity.h"
#include "boot_sleep/SleepActivity.h"
#include "browser/OpdsBookBrowserActivity.h"
#include "components/HeaderBackTapTarget.h"
#include "home/CrashActivity.h"
#include "home/FileBrowserActivity.h"
#ifdef RICKYOS_PRODUCT
#include "home/RickyStorageActivity.h"
#endif
#include "home/HomeActivity.h"
#include "home/InxRecentActivity.h"
#include "home/RecentBooksActivity.h"
#include "library/LibraryListActivity.h"
#include "network/CrossPointWebServerActivity.h"
#include "network/UsbDriveActivity.h"
#include "plugins/PluginCatalogActivity.h"
#include "reader/ReaderActivity.h"
#include "settings/OpdsServerListActivity.h"
#include "settings/SettingsActivity.h"
#include "util/FrontlightPanelActivity.h"
#include "util/FullScreenMessageActivity.h"
#include "util/ImageViewerActivity.h"
#include "util/UserGuide.h"

static portMUX_TYPE activityManagerSpinlock = portMUX_INITIALIZER_UNLOCKED;

extern HalGPIO gpio;

void ActivityManager::begin() {
#if defined(configNUM_CORES) && configNUM_CORES > 1
  constexpr BaseType_t renderTaskCore = 1;
#else
  constexpr BaseType_t renderTaskCore = 0;
#endif
#if CROSSPOINT_VECTOR_FONTS || FREEINK_DEVICE_EEGO_A4
  // FreeType rasterization runs on this task, and the deepest observed chain
  // is a glyph fault DURING LAYOUT: expat + parser + line-layout frames
  // (~3.5KB on Xtensa) with the scan converter's FT_RENDER_POOL_SIZE (4KB)
  // stack-resident band pool on top — a measured ~8KB peak that trips the
  // canary on an 8KB stack. Vector-font boards all have PSRAM-class RAM.
  constexpr uint32_t renderTaskStackBytes = 16384;
#else
  constexpr uint32_t renderTaskStackBytes = 8192;
#endif
  xTaskCreatePinnedToCore(&renderTaskTrampoline, "ActivityManagerRender",
                          renderTaskStackBytes,  // Stack size
                          this,                  // Parameters
                          1,                     // Priority
                          &renderTaskHandle,     // Task handle
                          renderTaskCore  // Keep long renders/cover decodes off CPU 0's idle watchdog when available
  );
  assert(renderTaskHandle != nullptr && "Failed to create render task");
}

void ActivityManager::renderTaskTrampoline(void* param) {
  auto* self = static_cast<ActivityManager*>(param);
  self->renderTaskLoop();
}

#if defined(RICKYOS_PRODUCT) && FREEINK_DEVICE_READPICO
namespace {
// The UI draws in black and white so every touch gets the fast refresh (~230 ms), which
// leaves curves and text edges stepped: a 300 ppi screen that looks like 200 ppi. Once
// input has been quiet this long, the same screen is redrawn into the 16-level frame and
// committed with the no-flash text-turn waveform, so a screen at rest looks like the
// reader's anti-aliased text. The next touch goes back to the fast B/W refresh; the panel
// keeps the 16-level state, so its gray edge pixels are driven back cleanly.
constexpr uint32_t kGraySettleDelayMs = 1500;
// UI gray-settle made every interactive screen flip between a B/W FAST frame
// and a 16-gray frame: after 1.5 s idle it settled to gray, and the next touch
// jumped back to B/W. Icon edges carry the most gray pixels, so that state
// switch flashed worst exactly where icons sit. Keep UI screens on a stable
// B/W FAST frame instead. Reader pages run their own refresh cadence and are
// never settled, so they are unaffected.
constexpr bool kEnableUiGraySettle = false;
// A text-turn settle only drives pixels it believes changed. Re-anchor the panel
// with a real GC16 clean often enough that differential drift cannot accumulate
// into a visible second image.
constexpr uint8_t kGrayCleanEvery = 24;
// Non-reader screens normally push FAST frames; sweep a full clean into the
// cadence so old pages cannot build up a grey floor. Each GC16 clean is a
// visible flash, so keep it deliberately sparse.
constexpr int kUiFullCleanEvery = 300;
// UI refresh preset cadence, matching ReaderRefresh::consumeRefreshMode so the
// four display presets affect every screen, not just reader page turns.
// ULTRA cleans every frame, HD every 5, FAST every 10, FASTEST keeps the sparse
// legacy cadence (maximum speed).
constexpr int kUiCleanEveryUltra = 1;
// Every GC16 clean flashes and costs a full waveform, so the default FAST UI
// cadence is deliberately sparse. Ghost residue is handled separately by the
// navigation path; these counters only re-anchor the panel after ordinary
// interaction frames. HD remains visibly cleaner; FASTEST keeps the legacy
// 300-frame sweep.
constexpr int kUiCleanEveryHd = 15;
constexpr int kUiCleanEveryFast = 40;

// Navigation ghosting: FAST-only light-sweep trial. Every main-tab switch uses
// pure FAST (DU), which never pre-blackens the panel, so no switch flashes.
// The selection capsule leaves a faint residue that DU alone clears only
// slowly; a full GC16 clean would erase it but flashes the whole screen, so it
// is deliberately NOT used here. gNavGhostSwitches merely wraps at this cadence
// so the old behaviour can be restored in one line; the reader's own periodic
// full-page clean scrubs any residue when a book is opened. This whole path is
// main-tab only (goToMainTab); reader page turns are unaffected.
constexpr int kNavGhostCleanAfterSwitches = 10;

// The earlier "two screens superimposed" failures were traced to stale scan-line
// queues and a driver state that only a panel restart / full clean resets; both
// fixes now ship in patch_rickyos_epdiy.py. Keep the simulator off (no real panel).
bool graySettleAllowed() {
#if defined(SIMULATOR)
  return false;
#else
  return true;
#endif
}

// Global UI text anti-aliasing. The renderer's native 4-bit glyph coverage is
// already smooth but light edge pixels disappear on e-paper; lifting them
// slightly toward ink keeps the gradient visible without thickening strokes.
// The reader installs its own curve for body text, which overrides this scope.
constexpr uint8_t kGlobalTextCurve[16] = {0, 1, 2, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 14, 15, 15};

// Both variables are touched only from the render task.
uint8_t gGraySettles = 0;
int gUiFramesSinceClean = 0;
// Number of FAST main-tab switches since the last idle ghost scrub. Render-task
// owned (only touched from renderTaskLoop), so no atomic needed.
int gNavGhostSwitches = 0;
}  // namespace
#endif

void ActivityManager::renderTaskLoop() {
  auto waitTicks = portMAX_DELAY;
  auto idleDelayTicks = portMAX_DELAY;
  uint32_t idleGeneration = 0;
  [[maybe_unused]] bool graySettlePending = false;
  while (true) {
    const bool idleArmed = waitTicks != portMAX_DELAY;
    const bool foreground = ulTaskNotifyTake(pdTRUE, waitTicks) != 0;
    waitTicks = portMAX_DELAY;
    // Name why an armed idle pass did not run; a reader page cache that never fills
    // looks the same from outside whichever of these fired.
    if (idleArmed && foreground) {
      LOG_DBG("ACT", "Idle render: preempted by an update");
    } else if (idleArmed && idleRenderCancelled(idleGeneration)) {
      const uint32_t generation = idleRenderGeneration.load(std::memory_order_relaxed);
      const bool byInput = idleGeneration != generation;
      LOG_DBG("ACT", "Idle render: cancelled (%s)",
              byInput ? lastIdleCancel.load(std::memory_order_relaxed)
                      : (isSwitchPending() ? "switch pending" : "update requested"));
      // One idle attempt per render, but a page turn's own touch-up or key release lands
      // during that render and used to spend the attempt: on device the reader's page
      // cache hit about 1 turn in 40. Input that queues no render re-arms the wait, so
      // the pass runs once input has been quiet for the delay. Anything that does render
      // (a turn, a switch, an update) arrives as a foreground wake instead.
      if (byInput && lastIdleCancelRearms.load(std::memory_order_relaxed) && !isSwitchPending() &&
          !requestedUpdate.load()) {
        idleGeneration = generation;
        waitTicks = idleDelayTicks;
        continue;
      }
    }
    RenderLock lock;
    if (currentActivity && pendingAction.load() == PendingAction::None) {
      HalPowerManager::Lock powerLock;
      if (foreground) {
        // Some renderers release the lock, so read activity-owned metadata
        // before calling them. Input during the render also cancels its idle pass.
        auto delayMs = currentActivity->idleRenderDelayMs();
#if defined(RICKYOS_PRODUCT) && FREEINK_DEVICE_READPICO
        graySettlePending = kEnableUiGraySettle && delayMs == 0 && currentActivity->wantsGraySettle() &&
                            graySettleAllowed();
        if (graySettlePending) delayMs = kGraySettleDelayMs;
#endif
        idleGeneration = idleRenderGeneration.load(std::memory_order_relaxed);
        display.setInverted(SETTINGS.screenInverted != 0);
#if defined(RICKYOS_PRODUCT) && FREEINK_DEVICE_READPICO
        const GfxRenderer::TextWeightScope globalTextWeight(renderer, kGlobalTextCurve);
        // Only a sparse sweep for screens that never settle (reader pages already
        // run their own refresh cadence). Forcing a full clean on the frame after
        // every settle made ordinary taps flash; the periodic GC16 settles below
        // are enough to keep the panel re-anchored.
        // Consume the tab-switch flag before the periodic-clean block so a
        // navigation frame can opt out of the GC16 clean. The user wants the
        // selection capsule to simply move with no panel flash on tab changes.
        const bool tabSwitchPending = mainTabSwitchRefreshPending.exchange(false, std::memory_order_relaxed);
        const bool statusOnlyPending = statusOnlyRefreshPending.exchange(false, std::memory_order_relaxed);
        // Typing (one frame per keystroke) and the short AI-explain
        // request/popup burst emit frames fast enough to drive this cadence to
        // a full flash mid-action. Those screens opt out; no other refresh
        // setting changes -- mode presets, tab switch and reader are untouched.
        if (!currentActivity->isReaderActivity() && !currentActivity->skipsFullRefreshCadence()) {
          // Resolve the UI clean cadence from the four display presets so the
          // refresh mode applies to every screen, not only reader page turns.
          // On a tab-switch frame we skip the clean and let the light HALF
          // waveform carry the moving selection; residual image is still
          // cleaned by the cadence on ordinary interaction frames.
          const uint8_t preset = SETTINGS.getRefreshMode();
          using Mode = CrossPointSettings::REFRESH_MODE;
          int cleanEvery = kUiFullCleanEvery;
          if (preset == Mode::REFRESH_MODE_ULTRA) cleanEvery = kUiCleanEveryUltra;
          else if (preset == Mode::REFRESH_MODE_HD) cleanEvery = kUiCleanEveryHd;
          else if (preset == Mode::REFRESH_MODE_FAST) cleanEvery = kUiCleanEveryFast;
          if (tabSwitchPending || statusOnlyPending) {
            gUiFramesSinceClean = 0;  // defer the periodic clean; this frame picks its own mode
          } else if (++gUiFramesSinceClean >= cleanEvery) {
            renderer.requestNextFullRefresh();
            gUiFramesSinceClean = 0;
          }
        }
        if (tabSwitchPending) {
          // FAST-only light-sweep trial: EVERY main-tab switch uses the DU
          // differential waveform (epd_fast / drive bank), which never
          // pre-blackens the panel, so no switch flashes -- including the one
          // that would previously have fired a full GC16. The debt counter is
          // retained at the same cadence but no longer forces a clean: it just
          // wraps, so reverting to a full clean is a one-line change. Any
          // residual capsule ghosting is scrubbed later by the reader's own
          // periodic full-page GC16, which repaints the whole panel. This block
          // is reached only from goToMainTab(): reader page turns never take it.
          if (!currentActivity->isReaderActivity() && ++gNavGhostSwitches >= kNavGhostCleanAfterSwitches) {
            gNavGhostSwitches = 0;
          }
          renderer.requestNextRefresh(HalDisplay::FAST_REFRESH);
        }
        if (statusOnlyPending) {
          // Battery percentage changed while the page was idle. E-ink keeps
          // the old pixels until a repaint; use the same no-flash waveform as
          // a navigation frame and do not charge this repaint to the clean
          // debt, so charging cannot trigger repeated full flashes.
          renderer.requestNextRefresh(HalDisplay::FAST_REFRESH);
        }
        // No idle wake is armed for nav ghosting any more: the (single, sparse)
        // scrub now happens on the switch frame itself. Ordinary activity idle
        // behaviour is unchanged.
        idleDelayTicks = delayMs != 0 ? pdMS_TO_TICKS(delayMs) : portMAX_DELAY;
#else
        idleDelayTicks = delayMs != 0 ? pdMS_TO_TICKS(delayMs) : portMAX_DELAY;
#endif
        currentActivity->render(std::move(lock));
        waitTicks = idleDelayTicks;
      } else if (!idleRenderCancelled(idleGeneration)) {
#if defined(RICKYOS_PRODUCT) && FREEINK_DEVICE_READPICO
        if (graySettlePending) {
          graySettlePending = false;
          settleToGray(std::move(lock), idleGeneration);
        } else {
          currentActivity->renderIdle(idleGeneration);
        }
#else
        currentActivity->renderIdle(idleGeneration);
#endif
      }
    }
    // An idle timeout must never acknowledge requestUpdateAndWait(): its
    // notification may have arrived while the idle callback was cancelling.
    if (!foreground) continue;
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL(&activityManagerSpinlock);
    waiter = waitingTaskHandle;
    waitingTaskHandle = nullptr;
    taskEXIT_CRITICAL(&activityManagerSpinlock);
    if (waiter) {
      xTaskNotify(waiter, 1, eIncrement);
    }
  }
}

#if defined(RICKYOS_PRODUCT) && FREEINK_DEVICE_READPICO
void ActivityManager::settleToGray(RenderLock&& lock, const uint32_t generation) {
  if (!renderer.beginGrayscale16()) return;
  const unsigned long started = millis();
  const GfxRenderer::TextWeightScope globalTextWeight(renderer, kGlobalTextCurve);
  renderer.setDisplayCapture(true);
  currentActivity->render(std::move(lock));
  renderer.setDisplayCapture(false);
  if (!renderer.isGrayscale16Active()) return;
  if (idleRenderCancelled(generation)) {
    // Input arrived while drawing: the B/W frame on the glass is still current.
    renderer.cancelGrayscale16();
    LOG_DBG("ACT", "Gray settle: cancelled by input");
    return;
  }
#if !defined(SIMULATOR)
  // The text-turn waveform only drives pixels it believes changed, so small errors in
  // the panel's real state build up across fast refreshes and settles (old screens show
  // through). Every few settles is a full GC16 clean instead.
  gGraySettles = static_cast<uint8_t>((gGraySettles + 1) % kGrayCleanEvery);
  display.setNextGray16Profile(gGraySettles == 0 ? 2 : 1);
#endif
  const bool committed = renderer.commitGrayscale16();
  LOG_DBG("ACT", "Gray settle: %s in %lu ms", committed ? "done" : "failed", millis() - started);
}
#endif

void ActivityManager::loop() {
#if defined(RICKYOS_PRODUCT) && FREEINK_DEVICE_READPICO && !defined(SIMULATOR)
  {
    // Page turns and UI frames leave the panel rails up so the next frame starts at once;
    // held up while nothing is driven, they let charge build in the film until old pages
    // show through new ones. Drop them once frames have stopped for a few seconds (the
    // PMIC's own 500 ms off-hold falls in the idle time). Never during a frame push.
    RenderLock railsLock(RenderLock::Mode::Try);
    if (railsLock.ownsLock()) display.railsOffIfIdle(2000);
  }
#endif
  if (mappedInput.consumeSuppressedRelease()) {
    resetHomeStandbyInput();
    return;
  }

  if (currentActivity && currentActivity->requiresExclusiveStorageLoop()) {
    currentActivity->loop();
    // An exclusive-storage activity must restart rather than navigate away:
    // processing a pending action here could re-enable filesystem users while
    // the USB host still owns the raw SD card.
    if (requestedUpdate.exchange(false) && renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
    return;
  }

  if (currentActivity && pendingAction.load() == PendingAction::None) {
    if (handleMainTabInput()) {
      resetHomeStandbyInput();
      return;
    }
#ifdef RICKYOS_PRODUCT
    // Standby is the screen at rest: only the side key (or Back) leaves it. Edge swipes
    // must not pull the control center or Home over it.
    const bool atRest = standbyShowing();
#else
    constexpr bool atRest = false;
#endif
    if (!atRest && !currentActivity->isHomeActivity() && mappedInput.wasHomeGesture()) {
      resetHomeStandbyInput();
      if (currentActivity->handleHomeGesture()) {
        return;
      }
      goHome();
      return;
    }

    // Touch users can also open the global control center from the status bar.
    bool statusBarTap = false;
#ifdef RICKYOS_PRODUCT
    const bool statusTapOpensPanel = SETTINGS.rickyGestureStatus != 0;  // Settings -> Gestures
#else
    constexpr bool statusTapOpensPanel = true;
#endif
    if (mappedInput.hasTouch() && statusTapOpensPanel) {
      int tx = 0;
      int ty = 0;
      if (currentActivity->usesMainTabBar()) {
        const Rect status = currentActivity->mainTabLayout().statusBar;
        statusBarTap = mappedInput.wasScreenTapped(tx, ty) && tx >= status.x && tx < status.x + status.width &&
                       ty >= status.y && ty < status.y + status.height;
      } else if (currentActivity->name == "Home" || currentActivity->name == "FileBrowser" ||
                 currentActivity->name == "Settings" || currentActivity->name == "NetworkModeSelection") {
        statusBarTap =
            mappedInput.wasScreenTapped(tx, ty) && ty >= 0 && ty < 44 && !HeaderBackTapTarget::contains(tx, ty);
      }
    }
    if (!atRest && currentActivity->name != "FrontlightPanel" && (statusBarTap || mappedInput.wasLightPanelGesture())) {
      resetHomeStandbyInput();
      // Over a book the panel adds its reading controls.
      const bool overReader = currentActivity->name == "EpubReader" || currentActivity->name == "XtcReader";
      auto panel = makeUniqueNoThrow<FrontlightPanelActivity>(renderer, mappedInput, overReader);
      if (!panel) {
        LOG_ERR("ACT", "OOM: frontlight panel (%u bytes)", static_cast<unsigned>(sizeof(FrontlightPanelActivity)));
        return;
      }
      pushActivity(std::move(panel));
      return;
    }

    // Note: do not hold a lock here, the loop() method must be responsible for acquire one if needed
    if (!handleHomeStandbyInput()) currentActivity->loop();
  }

  while (pendingAction.load() != PendingAction::None) {
    if (pendingAction.load() == PendingAction::Pop) {
      if (RenderLock::peek()) break;
      RenderLock lock;

      if (!currentActivity) {
        // Should never happen in practice
        LOG_ERR("ACT", "Pop set but currentActivity is null; ignoring pop request");
        pendingAction.store(PendingAction::None);
        continue;
      }

      ActivityResult pendingResult = std::move(currentActivity->result);

      // Destroy the current activity
      exitActivity(lock);
      pendingAction.store(PendingAction::None);

      if (stackActivities.empty()) {
        LOG_DBG("ACT", "No more activities on stack, going home");
        lock.unlock();  // goHome may acquire its own lock
        goHome();
        continue;  // Will launch goHome immediately

      } else {
        currentActivity = std::move(stackActivities.back());
        stackActivities.pop_back();
        resetHomeStandbyInput();
        LOG_DBG("ACT", "Popped from activity stack, new size = %zu", stackActivities.size());
        // Handle result if necessary
        if (currentActivity->resultHandler) {
          LOG_DBG("ACT", "Handling result for popped activity");

          // Move it here to avoid the case where handler calling another startActivityForResult()
          auto handler = std::move(currentActivity->resultHandler);
          currentActivity->resultHandler = nullptr;
          lock.unlock();  // Handler may acquire its own lock
          handler(pendingResult);
        }

        // Request an update to ensure the popped activity gets re-rendered
        if (pendingAction.load() == PendingAction::None) {
          requestUpdate();
        }

        // Handler may request another pending action, we will handle it in the next loop iteration
        continue;
      }

    } else if (pendingActivity) {
      // Current activity has requested a new activity to be launched
      if (RenderLock::peek()) break;
      RenderLock lock;

      if (pendingAction.load() == PendingAction::Replace) {
        // Destroy the current activity
        exitActivity(lock);
        // Clear the stack
        while (!stackActivities.empty()) {
          stackActivities.back()->onExit();
          stackActivities.pop_back();
        }
      } else if (pendingAction.load() == PendingAction::Push) {
        // Move current activity to stack
        stackActivities.push_back(std::move(currentActivity));
        // The parent's header back rect must not route taps on the pushed
        // screen (which may draw no header of its own).
        HeaderBackTapTarget::clear();
        LOG_DBG("ACT", "Pushed to activity stack, new size = %zu", stackActivities.size());
      }
      pendingAction.store(PendingAction::None);
      currentActivity = std::move(pendingActivity);
      resetHomeStandbyInput();

      // Drop any one-shot tap/release edge events the outgoing activity already
      // consumed this frame. The SDK's InputManager clears these in update(),
      // but a pushActivity runs mid-frame; without this, the incoming activity
      // re-reads the same tap and double-activates (observed crash with WeRead:
      // the second activation hit WiFi/render-lock interleaving and tripped
      // FreeRTOS xTaskPriorityDisinherit on the rendering mutex).
#if !defined(SIMULATOR)
      gpio.clearTouchTapEvent();
#endif

      lock.unlock();  // onEnter may acquire its own lock
      currentActivity->onEnter();

      // onEnter may request another pending action, we will handle it in the next loop iteration
      continue;
    }
  }

  if (pendingAction.load() == PendingAction::None && requestedUpdate.exchange(false)) {
    // Using direct notification to signal the render task to update
    // Increment counter so multiple rapid calls won't be lost
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  }
}

void ActivityManager::resetHomeStandbyInput() {
  standbyBackState = mappedInput.isPressed(MappedInputManager::Button::Back) ? StandbyBackState::WaitingForRelease
                                                                             : StandbyBackState::Idle;
}

bool ActivityManager::handleHomeStandbyInput() {
  const bool eligible =
      currentActivity && (currentActivity->isHomeActivity() ||
                          (currentActivity->usesMainTabBar() && currentActivity->mainTab() == MainTab::Recent &&
                           mainTabFocus == MainTabFocus::Tabs));
  if (!eligible || !SETTINGS.standbyShortcutEnabled) {
    resetHomeStandbyInput();
    return false;
  }

  const bool pressed = mappedInput.wasPressed(MappedInputManager::Button::Back);
  const bool released = mappedInput.wasReleased(MappedInputManager::Button::Back);
#ifdef RICKYOS_PRODUCT
  // Standby is never a touch gesture on Home: a rightward swipe from the left quarter
  // of the screen counts as Back, and turning the 最近翻过 page from its left book put
  // the device into Standby, whose brand screen reads as a reboot. Standby stays on
  // its own entries (Apps -> Standby, the physical keys).
  if (mappedInput.hasTouch() && mappedInput.wasBackGesture()) {
    resetHomeStandbyInput();
    return false;
  }
#endif
  // Touch Back gestures publish a complete pair in one frame, independent of
  // an inherited physical hold. They remain usable through the release barrier.
  if (pressed && released) {
    standbyBackState = StandbyBackState::Idle;
    goToStandby();
    return true;
  }

  switch (standbyBackState) {
    case StandbyBackState::Idle:
      if (pressed) standbyBackState = StandbyBackState::Pressed;
      break;
    case StandbyBackState::Pressed:
      if (released) {
        standbyBackState = StandbyBackState::Idle;
        goToStandby();
        return true;
      }
      if (!mappedInput.isPressed(MappedInputManager::Button::Back)) standbyBackState = StandbyBackState::Idle;
      break;
    case StandbyBackState::WaitingForRelease:
      if (!mappedInput.isPressed(MappedInputManager::Button::Back)) standbyBackState = StandbyBackState::Idle;
      break;
  }
  // Home Activities no longer handle Back themselves; ignored releases must
  // still allow independent touch input, including on the release frame.
  return false;
}

bool ActivityManager::handleMainTabInput() {
  if (!currentActivity || !currentActivity->usesMainTabBar()) return false;

  const MainTab currentTab = currentActivity->mainTab();
  const Rect tabBar = currentActivity->mainTabLayout().tabBar;
  const auto insideTabs = [&tabBar](const int x, const int y) {
    return x >= tabBar.x && x < tabBar.x + tabBar.width && y >= tabBar.y && y < tabBar.y + tabBar.height;
  };

  int x = 0;
  int y = 0;
  if (mappedInput.wasScreenTapped(x, y)) {
    if (insideTabs(x, y)) {
      const MainTab target = MainTabs::fromX(x - tabBar.x, tabBar.width);
      if (target != MainTab::None) {
        mainTabFocus = MainTabFocus::Content;
        if (target != currentTab)
          goToMainTab(target);
        else
          requestUpdate();
      }
      return true;
    }
    if (mainTabFocus == MainTabFocus::Tabs) {
      mainTabFocus = MainTabFocus::Content;
      requestUpdate();
    }
    return false;
  }

  if (mainTabFocus == MainTabFocus::Tabs && mappedInput.wasScreenTouchDown(x, y) && !insideTabs(x, y)) {
    mainTabFocus = MainTabFocus::Content;
    requestUpdate();
    return false;
  }

  if (mainTabEntryReleasePending) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
        mappedInput.wasReleased(MappedInputManager::Button::Down))
      mainTabEntryReleasePending = false;
    return true;
  }

  switch (mainTabFocus) {
    case MainTabFocus::Tabs:
      if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        goToMainTab(MainTabs::adjacent(currentTab, -1));
        return true;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        goToMainTab(MainTabs::adjacent(currentTab, 1));
        return true;
      }
      if (mappedInput.isPressed(MappedInputManager::Button::Left) ||
          mappedInput.isPressed(MappedInputManager::Button::Right)) {
        return true;
      }

      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        mainTabFocus = MainTabFocus::Content;
        requestUpdate();
        return true;
      }
      if (mappedInput.isPressed(MappedInputManager::Button::Confirm)) return true;

      if (mappedInput.wasPressed(MappedInputManager::Button::Down)) {
        mainTabFocus = MainTabFocus::Content;
        mainTabEntryReleasePending = true;
        currentActivity->selectMainTabContentEdge(MainTabContentEdge::First);
        requestUpdate();
        return true;
      }
      if (mappedInput.wasPressed(MappedInputManager::Button::Up)) {
        mainTabFocus = MainTabFocus::Content;
        mainTabEntryReleasePending = true;
        currentActivity->selectMainTabContentEdge(MainTabContentEdge::Last);
        requestUpdate();
        return true;
      }

      // Recent's Back is owned by the shared home Standby handler.
      if (currentTab == MainTab::Recent) return false;
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        goToMainTab(MainTabs::backTarget(currentTab));
        return true;
      }
      return mappedInput.isPressed(MappedInputManager::Button::Back);

    case MainTabFocus::Content:
      if (!currentActivity->mainTabBackReturnsToTabs()) return false;
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        mainTabFocus = MainTabFocus::Tabs;
        requestUpdate();
        return true;
      }
      return mappedInput.isPressed(MappedInputManager::Button::Back);
  }
  return false;
}

void ActivityManager::exitActivity(const RenderLock& lock) {
  // Note: lock must be held by the caller
  if (currentActivity) {
    currentActivity->onExit();
    currentActivity.reset();
  }
  // The outgoing screen's header back button must not eat taps on the next
  // screen; the next header draw re-records it.
  HeaderBackTapTarget::clear();
}

void ActivityManager::replaceActivity(std::unique_ptr<Activity>&& newActivity) {
  cancelIdleRender();
  mappedInput.resetHomeButtonInput();
  standbyBackState = StandbyBackState::Idle;
  // Note: no lock here, this is usually called by loop() and we may run into deadlock
  if (currentActivity) {
    // Defer launch if we're currently in an activity, to avoid deleting the current activity
    // leading to the "delete this" problem
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::Replace;
  } else {
    // No current activity, safe to launch immediately
    currentActivity = std::move(newActivity);
    resetHomeStandbyInput();
    currentActivity->onEnter();
  }
}

void ActivityManager::goToFileTransfer() { replaceActivityWith<CrossPointWebServerActivity>(); }

void ActivityManager::goToWebDav() {
  // Nutstore (坚果云) entry: if no account is configured, open the login/config
  // screen; otherwise go straight to the cloud browser.
#ifdef RICKYOS_PRODUCT
  if (!SETTINGS.rickyNutstoreAccount[0] || !SETTINGS.rickyNutstorePassword[0]) {
    replaceActivityWith<NutstoreConfigActivity>();
    return;
  }
  replaceActivityWith<NutstoreBrowserActivity>();
#else
  replaceActivityWith<CrossPointWebServerActivity>();
#endif
}

void ActivityManager::goToJoinNetwork() {
  // Post heap-defrag reboot: enter the web-server activity straight in Join
  // Network mode (skips mode selection, does not reboot again).
  replaceActivityWith<CrossPointWebServerActivity>(/*startInJoinNetwork=*/true);
}

void ActivityManager::goToUsbDrive() {
#if FREEINK_CAP_USB_MSC
  auto activity = makeUniqueNoThrow<UsbDriveActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: USB Drive activity");
    return;
  }
  replaceActivity(std::move(activity));
#else
  LOG_ERR("ACT", "USB Drive requested in a build without USB Drive capability");
#endif
}

void ActivityManager::goToSettings() { replaceActivityWith<SettingsActivity>(); }

void ActivityManager::goToStorageFromSettings() {
  // Storage is no longer a bottom tab; Settings opens this short-card grid and
  // Back returns to Settings instead of Home.
  replaceActivityWith<RickyStorageActivity>(/*fromSettings=*/true);
}

#ifndef RICKYOS_PRODUCT
void ActivityManager::goToUglyAvatar() { replaceActivityWith<UglyAvatarActivity>(); }
#endif

void ActivityManager::goToFileBrowser(std::string path) { replaceActivityWith<FileBrowserActivity>(std::move(path)); }

void ActivityManager::goToRecentBooks() { replaceActivityWith<RecentBooksActivity>(); }

void ActivityManager::goToInxRecent() { replaceActivityWith<InxRecentActivity>(); }

void ActivityManager::goToMainTab(const MainTab tab) {
  mainTabEntryReleasePending = false;
  if (tab != MainTab::None) {
    mainTabSwitchRefreshPending.store(true, std::memory_order_relaxed);
  }
  switch (tab) {
    case MainTab::Recent:
      goToInxRecent();
      return;
    case MainTab::Library:
#ifdef RICKYOS_PRODUCT
      goToLibrary();
#else
      goToFileBrowser();
#endif
      return;
    case MainTab::StorageFiles:
#ifdef RICKYOS_PRODUCT
      replaceActivityWith<RickyStorageActivity>();
#endif
      return;
    case MainTab::Settings:
      goToSettings();
      return;
    case MainTab::Statistics:
      goToReadingStats();
      return;
    case MainTab::Apps:
      goToApps();
      return;
    case MainTab::None:
      return;
  }
}

void ActivityManager::goToLibrary() {
  auto activity = makeUniqueNoThrow<LibraryListActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: library activity");
    return;
  }
  replaceActivity(std::move(activity));
}

void ActivityManager::goToBrowser() {
  const auto& servers = OPDS_STORE.getServers();
  // Skip the server picker when there's only one server configured
  if (servers.size() == 1) {
    replaceActivityWith<OpdsBookBrowserActivity>(servers[0]);
  } else {
    replaceActivityWith<OpdsServerListActivity>(true);
  }
}

void ActivityManager::goToPlugins(bool showOpds) {
  replaceActivityWith<PluginCatalogActivity>(showOpds, /*rootMode=*/true);
}

void ActivityManager::goToReader(std::string path, const bool allowFastInitialRefresh) {
  if (path.empty()) {
    goToFileBrowser("/");
    return;
  }
  if (FsHelpers::hasImageExtension(path)) {
    replaceActivityWith<ImageViewerActivity>(std::move(path));
    return;
  }
  auto activity = ReaderActivity::create(renderer, mappedInput, std::move(path), allowFastInitialRefresh);
  if (activity) replaceActivity(std::move(activity));
}

void ActivityManager::goToSleep(bool fromTimeout) {
  if (replaceActivityWith<SleepActivity>(fromTimeout)) {
    loop();  // The caller sleeps immediately after this returns, so render now.
  }
}

void ActivityManager::goToBoot() { replaceActivityWith<BootActivity>(); }

bool ActivityManager::goToPostOtaBoot(bool allowAutoPreload) {
  return replaceActivityWith<BootActivity>(BootActivity::Mode::PostOta, allowAutoPreload);
}

void ActivityManager::goToFullScreenMessage(std::string message, EpdFontFamily::Style style) {
  replaceActivityWith<FullScreenMessageActivity>(std::move(message), style);
}

void ActivityManager::goHome(HomeMenuItem initialMenuItem) {
  if (!CrossPointSettings::requiresOnboarding(SETTINGS.onboardingVersion)) {
    UserGuide::installIfPending(static_cast<Language>(SETTINGS.language) == Language::ZH_CN);
  }
  if (SETTINGS.uiTheme == CrossPointSettings::UI_THEME::INX) {
    mainTabFocus = MainTabFocus::Tabs;
    mainTabEntryReleasePending = false;
    goToInxRecent();
    return;
  }
  if (initialMenuItem == HomeMenuItem::NONE && currentActivity) {
    const auto& activityName = currentActivity->name;
    if (activityName == "FileBrowser") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "Library") {
      initialMenuItem = HomeMenuItem::LIBRARY;
    } else if (activityName == "OpdsBookBrowser") {
      initialMenuItem = HomeMenuItem::OPDS_BROWSER;
    } else if (activityName == "CrossPointWebServer") {
      initialMenuItem = HomeMenuItem::FILE_TRANSFER;
    } else if (activityName == "Settings") {
      initialMenuItem = HomeMenuItem::SETTINGS_MENU;
    }
  }
  replaceActivityWith<HomeActivity>(initialMenuItem);
}
void ActivityManager::goToCrashReport() { replaceActivityWith<CrashActivity>(); }

void ActivityManager::goToApps() { replaceActivityWith<AppsMenuActivity>(); }

#ifdef RICKYOS_PRODUCT
void ActivityManager::goToReadingStatsMenu() { goToRickyReadingStats(); }
#else
void ActivityManager::goToReadingStatsMenu() { replaceActivityWith<ReadingStatsMenuActivity>(); }
#endif
#ifdef RICKYOS_PRODUCT
void ActivityManager::goToRickyReadingStats() { replaceActivityWith<RickyReadingStatsActivity>(); }
#endif

#ifdef RICKYOS_PRODUCT
void ActivityManager::goToReadingStats() { goToRickyReadingStats(); }
#else
void ActivityManager::goToReadingStats() { replaceActivityWith<ReadingStatsActivity>(true); }
#endif

#ifndef RICKYOS_PRODUCT
void ActivityManager::goToSudoku() { replaceActivityWith<SudokuMenuActivity>(); }

void ActivityManager::goToSokoban() { replaceActivityWith<SokobanGameActivity>(); }

void ActivityManager::goToMinesweeper() { replaceActivityWith<MinesweeperMenuActivity>(); }

void ActivityManager::goToGame2048() { replaceActivityWith<Game2048Activity>(); }

void ActivityManager::goToPixelSwitch() { replaceActivityWith<PixelSwitchActivity>(); }

void ActivityManager::goToWoodfish() { replaceActivityWith<WoodfishActivity>(); }

void ActivityManager::goToBuddy() { replaceActivityWith<BuddyActivity>(); }

#ifdef ENABLE_CHINESE_VERSION
void ActivityManager::goToChineseChess() { replaceActivityWith<ChineseChessMenuActivity>(); }
#endif
#endif

void ActivityManager::goToCalculator() { replaceActivityWith<CalculatorActivity>(); }

void ActivityManager::goToVocabulary() { replaceActivityWith<VocabularyActivity>(); }

void ActivityManager::goToQuotes() { replaceActivityWith<QuotesActivity>(); }

void ActivityManager::goToWeather() { replaceActivityWith<WeatherActivity>(); }

void ActivityManager::goToRss() { replaceActivityWith<RssActivity>(); }

void ActivityManager::goToAgenda() { replaceActivityWith<AgendaActivity>(); }

void ActivityManager::goToAirPage() { replaceActivityWith<AirPageActivity>(); }

void ActivityManager::goToStandby() { replaceActivityWith<StandbyActivity>(); }

#ifdef RICKYOS_PRODUCT
bool ActivityManager::standbyShowing() const { return currentActivity && currentActivity->name == "Standby"; }

void ActivityManager::openStandby() {
  if (standbyShowing() || isSwitchPending()) return;
  auto standby = makeUniqueNoThrow<StandbyActivity>(renderer, mappedInput);
  if (!standby) {
    LOG_ERR("ACT", "OOM: standby");
    return;
  }
  pushActivity(std::move(standby));
}

void ActivityManager::closeStandby() {
  if (!standbyShowing() || isSwitchPending()) return;
  popActivity();  // back to the page under it; Home when Standby was the only one
}
#endif
#ifdef RICKYOS_PRODUCT
void ActivityManager::goToStandbySettings() { replaceActivityWith<RickyStandbySettingsActivity>(); }
#endif

#ifdef ENABLE_CHINESE_VERSION
void ActivityManager::goToWeRead() { replaceActivityWith<WeReadActivity>(); }
#endif

void ActivityManager::pushActivity(std::unique_ptr<Activity>&& activity) {
  cancelIdleRender();
  mappedInput.resetHomeButtonInput();
  standbyBackState = StandbyBackState::Idle;
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while pushActivity is not expected");
    pendingActivity.reset();
  }
  pendingActivity = std::move(activity);
  pendingAction = PendingAction::Push;
}

void ActivityManager::popActivity() {
  cancelIdleRender();
  mappedInput.resetHomeButtonInput();
  standbyBackState = StandbyBackState::Idle;
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while popActivity is not expected");
    pendingActivity.reset();
  }
  pendingAction = PendingAction::Pop;
}

bool ActivityManager::preventAutoSleep() const { return currentActivity && currentActivity->preventAutoSleep(); }

bool ActivityManager::requiresExclusiveStorageLoop() const {
  return currentActivity && currentActivity->requiresExclusiveStorageLoop();
}

bool ActivityManager::isReaderActivity() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isReaderActivity(); }) ||
         (currentActivity && currentActivity->isReaderActivity());
}

bool ActivityManager::keepsBluetoothAlive() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->keepsBluetoothAlive(); }) ||
         (currentActivity && currentActivity->keepsBluetoothAlive());
}

bool ActivityManager::deferBluetoothStart() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->deferBluetoothStart(); }) ||
         (currentActivity && currentActivity->deferBluetoothStart());
}

bool ActivityManager::handleForcedRefresh() {
  cancelIdleRender();
  return currentActivity && currentActivity->handleForcedRefresh();
}

bool ActivityManager::skipLoopDelay() const { return currentActivity && currentActivity->skipLoopDelay(); }

ScreenshotInfo ActivityManager::getScreenshotInfo() const {
  if (currentActivity) {
    return currentActivity->getScreenshotInfo();
  }
  return {};
}

void ActivityManager::prepareForSleep() {
  RenderLock lock;
  for (const auto& activity : stackActivities) activity->prepareForSleep();
  if (currentActivity) currentActivity->prepareForSleep();
}

void ActivityManager::requestUpdate(bool immediate) {
  cancelIdleRender();
  if (immediate) {
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  } else {
    // Deferring the update until current loop is finished
    // This is to avoid multiple updates being requested in the same loop
    requestedUpdate = true;
  }
}
void ActivityManager::requestStatusRefresh() {
  statusOnlyRefreshPending.store(true, std::memory_order_relaxed);
  requestUpdate();
}

void ActivityManager::requestUpdateAndWait() {
  cancelIdleRender();
  if (!renderTaskHandle) {
    return;
  }

  // Atomic section to perform checks
  taskENTER_CRITICAL(&activityManagerSpinlock);
  auto currTaskHandler = xTaskGetCurrentTaskHandle();
  bool holdingRenderLock = (xSemaphoreGetMutexHolder(renderingMutex) == currTaskHandler);
  bool isRenderTask = (currTaskHandler == renderTaskHandle);
  bool alreadyWaiting = (waitingTaskHandle != nullptr);
  if (!alreadyWaiting && !isRenderTask && !holdingRenderLock) {
    waitingTaskHandle = currTaskHandler;
  }
  taskEXIT_CRITICAL(&activityManagerSpinlock);

  // Render task cannot call requestUpdateAndWait() or it will cause a deadlock
  assert(!isRenderTask && "Render task cannot call requestUpdateAndWait()");

  // There should never be the case where 2 tasks are waiting for a render at the same time
  assert(!alreadyWaiting && "Already waiting for a render to complete");

  // Cannot call while holding RenderLock or it will cause a deadlock
  assert(!holdingRenderLock && "Cannot call requestUpdateAndWait() while holding RenderLock");

  xTaskNotify(renderTaskHandle, 1, eIncrement);
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

// RenderLock

RenderLock::RenderLock(Mode mode) {
  isLocked = xSemaphoreTake(activityManager.renderingMutex, mode == Mode::Try ? 0 : portMAX_DELAY) == pdTRUE;
  assert((mode == Mode::Try || isLocked) && "Blocking render lock acquisition failed");
}

RenderLock::RenderLock(Activity&) : RenderLock(Mode::Blocking) {}

RenderLock::~RenderLock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

void RenderLock::unlock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

/**
 *
 * Checks if renderingMutex is busy.
 *
 * @return true if renderingMutex is busy, otherwise false.
 *
 */
bool RenderLock::peek() { return xQueuePeek(activityManager.renderingMutex, NULL, 0) != pdTRUE; };
