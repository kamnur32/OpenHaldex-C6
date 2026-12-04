#include <OpenHaldexC6_IO.h>
#include <OpenHaldexC6_can.h>
#include <OpenHaldexC6_WiFi.h>
#include <OpenHaldexC6_OTA.h> // otaWebClientActive(): bridge-mode browsers hold WiFi up
#include <OpenHaldexC6_Analyzer.h> // setAnalyzerMode(): enabling the controller leaves analyzer mode
#include <OpenHaldexC6_BLE.h>      // bleIsRunning(): the radio has to be down before the chip sleeps
#include <OpenHaldexC6_Calculations.h> // haldexLearnActive / longLearnActive: never park mid-learn
#include "esp_pm.h"                // release/take the no-light-sleep lock around deliberate sleep
#include "esp_sleep.h"             // deep park: explicit light sleep, woken by CAN_RX
#include "esp_timer.h"             // deep park: time asleep (esp_timer keeps counting through light sleep)

// ---- Defines -------------------------------------------------------------------

// Low-power state:
//   WATCHING = WiFi Active, Normal IO
//   SLEEPING = WiFi, Bluetooth and LED off. With canSleepAggressive the module also
//              "deep parks" whenever both buses are silent (see lpDeepPark()).
#define LP_WATCHING 0
#define LP_SLEEPING 1

// Deep park (CAN Sleep (Aggressive)). While SLEEPING with both buses silent for
// lowPowerDeepIdleMs, both TWAI controllers are stopped, both TCAN1044s go to
// standby and the whole chip light-sleeps - every task frozen, no timer wake-ups
// - until the first frame on either bus pulls a CAN_RX pin low. The CAN bridge
// is back within a couple of milliseconds of that edge.
#define LP_PARK_SETTLE_MS 2           // transceivers just went to standby: let RXD settle before trusting it
#define LP_PARK_CONFIRM_MS 250         // after a CAN_RX wake: CAN live up to this long for a frame (a slow
                                       // heartbeat keeps the bridge up); none = it was a glitch, sleep again
#define LP_PARK_PROBE_S 20             // safety net: wake this often even if no edge came...
#define LP_PARK_PROBE_LISTEN_MS 40     // ...and listen this long

// ---- Statics -------------------------------------------------------------------

static uint8_t  lpState              = LP_WATCHING;
static uint32_t lpNoClientsSince     = 0;
static uint32_t lpLastFpsCheck       = 0;
static uint32_t lpLastChassisSnap    = 0;
static uint32_t lpLastHaldexSnap     = 0;
static uint32_t lpChassisFps         = 0;
static uint32_t lpHaldexFps          = 0;

static uint32_t sleepCalSum          = 0; // chassis fps summed over the current window
static uint16_t sleepCalSecs         = 0; // seconds in the current window

// Bench mode support (PR #39): latches true the first time real CAN traffic is
// seen on either bus this power cycle. Once set, benchMode stops suppressing
// sleep - the unit is demonstrably harnessed - so a forgotten toggle can't
// weaken the parked-car battery protection. Not persisted; resets on boot.
static bool everSawCANThisSession = false;

// Aggressive-mode state.
static bool     lpTransceiversStandby = false; // CAN_RS pins driven high (TCAN1044 standby)
static bool     lpTasksSuspended      = false; // background periodic tasks parked
static uint32_t lpAwakeSinceMs        = 0;     // SLEEPING began, or CAN last came back from a park
static bool     lpParkDisabled        = false; // light sleep kept failing: stop trying until reboot

// Background tasks paused while LP_SLEEPING + aggressive. None of these have
// anything useful to do without bus traffic - frame generators TX into a
// dead bus, broadcastOpenHaldex sends state nobody is listening to,
// showHaldexState logs to a serial port that is almost certainly closed.
// Frame generators are only resumed in standalone mode (they were never
// running in OEM mode - see setupTasks()).
struct LpManagedTask { TaskHandle_t *handle; };
static const LpManagedTask lpManagedTasks[] = {
  { &handleBroadcastOpenHaldex },
  { &handleShowHaldexState },
  { &handleStandaloneFrames }, // runs in both modes, idles itself when not needed (V11.00.7)
};

// ---- Small helpers -------------------------------------------------------------

// Light sleep is only allowed while the low-power state machine has
// deliberately put the module to sleep. No-op when CAN sleep is off (no lock).
static void pmAllowLightSleep(bool allow)
{
  if (pmNoLightSleepLock == nullptr)
    return;
  esp_pm_lock_handle_t lk = (esp_pm_lock_handle_t)pmNoLightSleepLock;
  if (allow)
    esp_pm_lock_release(lk);
  else
    esp_pm_lock_acquire(lk);
}

// TCAN1044: RS pin HIGH = standby (only its low-power wake receiver runs, a few uA;
//           it pulls RXD low on bus activity), RS pin LOW = normal operation.
// In standby the pins are latched with gpio_hold so the level survives light sleep
// whatever the sleep GPIO setup does to ordinary outputs (the TCAN1044's own pull-up
// on RS would also keep it in standby).
static void lpSetTransceiverStandby(bool standby)
{
  if (standby == lpTransceiversStandby) return;
  if (standby)
  {
    digitalWrite(CAN0_RS, HIGH);
    digitalWrite(CAN1_RS, HIGH);
    gpio_hold_en((gpio_num_t)CAN0_RS);
    gpio_hold_en((gpio_num_t)CAN1_RS);
  }
  else
  {
    gpio_hold_dis((gpio_num_t)CAN0_RS); // release first: a held pin ignores writes
    gpio_hold_dis((gpio_num_t)CAN1_RS);
    digitalWrite(CAN0_RS, LOW);
    digitalWrite(CAN1_RS, LOW);
  }
  lpTransceiversStandby = standby;
}

// ---- Deep park -----------------------------------------------------------------
//
// The old Aggressive mode put the transceivers in standby and waited for an edge
// ISR. An edge interrupt is not a light-sleep wake source (only a level is), the
// CAN controllers stayed running and several tasks wake every 10 ms, so the chip
// never stayed asleep for long. And once one edge had come (a module waking the
// bus for a moment, the alarm, the key nearby), the transceivers stayed in normal
// mode until the next drive. Deep park instead stops CAN outright and sleeps the
// whole chip with a level wake on both CAN_RX pins.

// Neither bus has carried a frame for `ms`.
static bool lpBusesQuietFor(uint32_t now, uint32_t ms)
{
  const uint32_t c = lastCANChassisTick; // copies: the CAN tasks write these
  const uint32_t h = lastCANHaldexTick;
  return (c == 0 || (now - c) >= ms) && (h == 0 || (now - h) >= ms);
}

// Stop both controllers (nothing can be sent while parked, and twai_stop also
// drops the driver's power-management lock), then put both transceivers in
// standby. Changes nothing and returns false if a controller isn't running -
// mid bus-off recovery canBusRecovery() owns it.
static bool lpParkCan()
{
  twai_status_info_t s0 = {}, s1 = {};
  if (twai_get_status_info_v2(twaiBus0, &s0) != ESP_OK || twai_get_status_info_v2(twaiBus1, &s1) != ESP_OK)
    return false;
  if (s0.state != TWAI_STATE_RUNNING || s1.state != TWAI_STATE_RUNNING)
    return false;
  if (twai_stop_v2(twaiBus0) != ESP_OK)
    return false;
  if (twai_stop_v2(twaiBus1) != ESP_OK)
  {
    twai_start_v2(twaiBus0);
    return false;
  }
  lpSetTransceiverStandby(true);
  return true;
}

// Transceivers back to normal first, so the controllers start on a live bus.
static void lpUnparkCan()
{
  lpSetTransceiverStandby(false);
  twai_start_v2(twaiBus0); // INVALID_STATE (already running) is harmless
  twai_start_v2(twaiBus1);
}

// CAN live for up to `ms`: did either bus deliver a frame? Returns at the first one.
static bool lpCanHeard(uint32_t ms)
{
  const uint32_t c0 = lpChassisFrameCount;
  const uint32_t h0 = lpHaldexFrameCount;
  for (uint32_t waited = 0; waited < ms; waited += 5)
  {
    vTaskDelay(pdMS_TO_TICKS(5));
    if (lpChassisFrameCount != c0 || lpHaldexFrameCount != h0)
      return true;
  }
  return false;
}

// Deep park only once it can't get in anyone's way.
static bool lpParkAllowed(uint32_t now)
{
  if (lpParkDisabled || !everSawCANThisSession)
    return false; // bench (never harnessed this power cycle): keep USB serial and flashing usable
  if (WiFi.getMode() != WIFI_OFF || bleIsRunning())
    return false; // loop() and the BLE task take the radios down; wait for them
  if (analyzerMode || analyzerSerial || haldexLearnActive || longLearnActive || isOTAUpdateInProgress())
    return false;
  if ((now - lpAwakeSinceMs) < lowPowerDeepIdleMs)
    return false; // just went SLEEPING or just woke: give the bus a fair chance first
  return lpBusesQuietFor(now, lowPowerDeepIdleMs);
}

// Park CAN and sleep the chip until either bus has traffic again. Runs in the
// updateTriggers task and blocks it (the rest of the system is frozen while the
// chip sleeps, and runs normally in the short listens). Returns with both
// controllers running and both transceivers in normal mode, i.e. the bridge live.
static void lpDeepPark()
{
  if (!lpParkCan())
    return;

  lpParkCount = lpParkCount + 1;
  DEBUG("Low power: both buses silent %lu s - CAN parked, chip asleep until the next frame",
        (unsigned long)(lowPowerDeepIdleMs / 1000UL));
  const int64_t parkedAtUs = esp_timer_get_time();
  uint8_t sleepFailures = 0;

  while (true)
  {
    vTaskDelay(pdMS_TO_TICKS(LP_PARK_SETTLE_MS));
    const bool rxIdle = gpio_get_level((gpio_num_t)CAN0_RX) == 1 && gpio_get_level((gpio_num_t)CAN1_RX) == 1;

    esp_err_t sleepErr = ESP_FAIL;
    int64_t sleptUs = 0;
    if (rxIdle)
    {
      // Wake on either CAN_RX going low (the standby TCAN1044 pulls it low on the
      // first frame), or after LP_PARK_PROBE_S as a safety net. Automatic light
      // sleep leaves its own timer armed, so set the timer fresh.
      esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
      gpio_wakeup_enable((gpio_num_t)CAN0_RX, GPIO_INTR_LOW_LEVEL);
      gpio_wakeup_enable((gpio_num_t)CAN1_RX, GPIO_INTR_LOW_LEVEL);
      esp_sleep_enable_gpio_wakeup();
      esp_sleep_enable_timer_wakeup((uint64_t)LP_PARK_PROBE_S * 1000000ULL);
#if SOC_PM_SUPPORT_TOP_PD
      // CAN_RX are ordinary (not LP) GPIOs: their wake logic and the TWAI controllers
      // live in the TOP domain, so it stays powered in light sleep. Set once and left on.
      static bool topDomainHeld = false;
      if (!topDomainHeld)
      {
        topDomainHeld = esp_sleep_pd_config(ESP_PD_DOMAIN_TOP, ESP_PD_OPTION_ON) == ESP_OK;
      }
#endif
      const int64_t t0 = esp_timer_get_time();
      sleepErr = esp_light_sleep_start();
      sleptUs = esp_timer_get_time() - t0;
      esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
      esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
      gpio_wakeup_disable((gpio_num_t)CAN0_RX); // also sets their interrupt type back to disabled
      gpio_wakeup_disable((gpio_num_t)CAN1_RX);
    }

    // Whatever woke us - a frame, the probe timer, a glitch - look with CAN live.
    // Slept the whole probe period = the timer: a short look will do. Anything
    // else came off a CAN_RX line: give a slow bus time to show its next frame.
    const bool probeWake = sleepErr == ESP_OK && sleptUs >= (int64_t)LP_PARK_PROBE_S * 1000000LL - 100000LL;
    lpUnparkCan();
    if (lpCanHeard(probeWake ? LP_PARK_PROBE_LISTEN_MS : LP_PARK_CONFIRM_MS))
    {
      if (probeWake)
      {
        // Asleep the full probe period while the bus was busy: the wake line missed it.
        lpProbeWakeCount = lpProbeWakeCount + 1;
        DEBUG("Low power: the %d s probe found CAN traffic - the CAN_RX wake did not fire", LP_PARK_PROBE_S);
      }
      break; // traffic: stay live
    }

    if (!rxIdle)
      break; // a CAN_RX pin held low with no frames: stay awake, updateTriggers retries later

    if (sleepErr != ESP_OK)
    {
      // Refused or failed with the bus idle. Never spin on it.
      if (++sleepFailures >= 3)
      {
        lpParkDisabled = true;
        DEBUG("Low power: light sleep failed %d times (err %d) - deep park off until restart",
              (int)sleepFailures, (int)sleepErr);
        break;
      }
    }
    else
    {
      sleepFailures = 0;
    }

    if (!lpParkCan())
      break; // couldn't stop a controller: stay live, retry later
  }

  lpParkedSeconds = lpParkedSeconds + (uint32_t)((esp_timer_get_time() - parkedAtUs) / 1000000LL);
  DEBUG("Low power: CAN live again (parked %lu s)",
        (unsigned long)((esp_timer_get_time() - parkedAtUs) / 1000000LL));
}

static void lpSuspendBackgroundTasks()
{
  if (lpTasksSuspended) return;
  for (uint8_t i = 0; i < sizeof(lpManagedTasks) / sizeof(lpManagedTasks[0]); i++)
  {
    TaskHandle_t handle = *lpManagedTasks[i].handle;
    if (handle && eTaskGetState(handle) != eSuspended)
    {
      vTaskSuspend(handle);
    }
  }
  lpTasksSuspended = true;
}

static void lpResumeBackgroundTasks()
{
  if (!lpTasksSuspended) return;
  for (uint8_t i = 0; i < sizeof(lpManagedTasks) / sizeof(lpManagedTasks[0]); i++)
  {
    TaskHandle_t handle = *lpManagedTasks[i].handle;
    if (handle && eTaskGetState(handle) == eSuspended)
    {
      vTaskResume(handle);
    }
  }
  lpTasksSuspended = false;
}

// ---- Setup ---------------------------------------------------------------------

void setupIO()
{
  // using the TCAN1044 for CAN control
  // A pad hold survives a watchdog / panic reset: if the unit restarted while deep
  // parked, RS would still be latched high (standby) and the writes below ignored.
  gpio_hold_dis((gpio_num_t)CAN0_RS);
  gpio_hold_dis((gpio_num_t)CAN1_RS);
  pinMode(CAN0_RS, OUTPUT);   // gpio for controlling can_0 state - enabled or disabled
  pinMode(CAN1_RS, OUTPUT);   // gpio for controlling can_0 slope - enabled or disabled
  digitalWrite(CAN0_RS, LOW); // set chip enable
  digitalWrite(CAN1_RS, LOW); // set chip enable

  pinMode(gpioHbIn, INPUT_PULLDOWN);    // gpio for handbrake in signal (pulldown so floating harness draws 0mA)
  pinMode(gpioBrakeIn, INPUT_PULLDOWN); // gpio for brake in signal (pulldown so floating harness draws 0mA)
  pinMode(gpioHbOut, OUTPUT);    // gpio for handbrake out signal
  pinMode(gpioBrakeOut, OUTPUT); // gpio for brake out signal

  strip.begin();            // begin RGB LED onboard
  strip.setBrightness(255); // always full library scale; brightness controlled via color values
}

// One second of the sleep auto-setup. Counts only while nobody is connected,
// the car is parked with the ignition off (KL15, where the car sends it) and
// CAN has been seen this session (not on the bench). Anything else restarts
// the 15 min window.
static void sleepCalTick(bool noClients)
{
  const bool parked = receivedVehicleSpeed == 0 && (receivedVehicleRpm == 0 || !hasCANChassis) && !ignitionOn();
  if (!noClients || !parked || !everSawCANThisSession)
  {
    sleepCalSum = 0;
    sleepCalSecs = 0;
    return;
  }

  if (sleepCalSecs == 0)
  {
    canSleepEnabled = true;
    canSleepAggressive = true;
    DEBUG("Sleep auto-setup: measuring parked bus for %u s", (unsigned)SLEEP_CAL_WINDOW_S);
  }
  sleepCalSum += lpChassisFps;
  sleepCalSecs++;
  if (sleepCalSecs < SLEEP_CAL_WINDOW_S)
    return;

  sleepCalAvgFps = (uint16_t)(sleepCalSum / sleepCalSecs);
  uint32_t t = sleepCalAvgFps + SLEEP_CAL_MARGIN_FPS;
  t = ((t + 9) / 10) * 10; // slider step
  lpWakeThresholdFps = (uint16_t)constrain(t, 100UL, 2000UL);
  sleepCalState = SLEEP_CAL_DONE;
  DEBUG("Sleep auto-setup: parked avg %u fps -> wake threshold %u fps",
        (unsigned)sleepCalAvgFps, (unsigned)lpWakeThresholdFps);
}

// Step to the next mode, as both mode buttons do. Standalone skips Expert and
// never lands on Stock (Stock = passthrough, which standalone doesn't have).
// V11.00.8: one copy for both buttons (it was two identical 35-line copies).
static void cycleToNextMode()
{
  if (disableController)
  {
    return; // controller disabled: the mode stays Stock (same rule as requestMode)
  }

  uint8_t nextMode = (uint8_t)state.mode + 1; // Determine the next mode in the sequence.

  if (isStandalone)
  {
    // In standalone mode, skip MODE_EXPERT when cycling through modes as it's not used.
    if (nextMode == MODE_EXPERT)
    {
      nextMode++;
    }
  }

  if (nextMode < (uint8_t)openHaldexMode_t_MAX)
  {
    state.mode = (openHaldexMode_t)nextMode; // If the next mode is valid, change the current mode to it.
  }
  // On overflow, start over from MODE_STOCK.
  else
  {
    if (!isStandalone)
    {
      state.mode = MODE_STOCK; // If in non-standalone mode, loop back to MODE_STOCK after the last mode.
    }
    else
    {
      state.mode = MODE_FWD; // If in standalone mode, loop back to MODE_FWD after the last mode.
    }
  }
  lastMode = state.mode;
}

void modeChange(void)
{
#if enableDebug
  DEBUG("Internal mode button pressed!");
#endif
  if (disableOnboardButton)
    return; // onboard button disabled, ignore press
  cycleToNextMode();
}

bool requestMode(uint8_t mode)
{
  if (mode >= (uint8_t)openHaldexMode_t_MAX || disableController)
  {
    return false;
  }

  if (isStandalone && mode == MODE_STOCK)
  {
    state.mode = (openHaldexMode_t)lastMode; // Stock is passthrough-only: standalone keeps the last driving mode
  }
  else
  {
    state.mode = (openHaldexMode_t)mode;
  }
  lastMode = state.mode;
  return true;
}

// Standalone on / off (V11.00.12). Stock is passthrough-only and standalone has no
// car frames to pass through, so switching standalone on while in Stock moves to FWD
// - the same place the mode button lands when it wraps in standalone. Used by the
// web UI, the gauges (ESP-NOW) and the serial lab, so they all behave the same.
void setStandaloneMode(bool on)
{
  isStandalone = on; // the frame task follows on its own (ownFramesActive)
  if (isStandalone && state.mode == MODE_STOCK && !disableController)
  {
    state.mode = MODE_FWD;
    lastMode = state.mode;
  }
}

void setControllerDisabled(bool disabled)
{
  disableController = disabled;
  if (disableController)
  {
    state.mode = MODE_STOCK;
    lastMode = 0;
  }
  if (!disableController && analyzerMode)
  {
    setAnalyzerMode(false);
  }
}

void modeChangeExt(void)
{
#if enableDebug
  DEBUG("External mode button pressed!");
#endif
  if (disableExternalButton)
    return; // external button disabled, ignore press
  if (extBtnForceMode)
    return; // Hold mode: short press has no effect; only hold triggers force mode
  cycleToNextMode();
}

void modeChangeExtLong(void)
{
#if enableDebug
  DEBUG("External mode button long pressed!");
#endif

  extButtonForceModeFlag = true;
}

// Button let go: ends the "hold to force the mode" (V11.00.8 - this was never
// bound, so one hold forced the mode until reboot). Also fires after a short
// press, where clearing an already-clear flag does nothing.
void modeChangeExtLongOff(void)
{
#if enableDebug
  DEBUG("External mode button released");
#endif

  extButtonForceModeFlag = false;
}

void setupButtons()
{
  // setup buttons / inputs
  btnMode.setMenuCount(0);
  btnMode.setMenuLevel(0);           // Use the functions bound to the first menu associated with the button
  btnMode.setMode(Mode_Synchronous); // can be caught in the main loop - no rush

  btnModeExt.setMenuCount(0);
  btnModeExt.setMenuLevel(0);           // Use the functions bound to the first menu associated with the button
  btnModeExt.setMode(Mode_Synchronous); // can be caught in the main loop - no rush

  // InterruptButton::m_RTOSservicerStackDepth = 4096; // Use larger values for more memory intensive functions if using Asynchronous mode.
  btnMode.bind(Event_KeyPress, 0, &modeChange);            // short press: cycle mode
  btnMode.bind(Event_LongKeyPress, 0, &resetWifi); // long press: clear WiFi password + restore default SSID, restart AP open

  btnModeExt.bind(Event_KeyPress, 0, &modeChangeExt);         // short press: cycle mode (external button)
  btnModeExt.bind(Event_LongKeyPress, 0, &modeChangeExtLong); // long press: force mode (external button)
  btnModeExt.bind(Event_KeyUp, 0, &modeChangeExtLongOff);     // released: stop forcing
}

// ---- Main code -----------------------------------------------------------------

void updateTriggers(void *arg)
{
  while (1)
  {
    const uint32_t now = millis();
    const uint32_t lastChassisMs = lastCANChassisTick; // copies: the CAN tasks write these
    const uint32_t lastHaldexMs = lastCANHaldexTick;
    hasCANChassis = (lastChassisMs != 0) && ((now - lastChassisMs) <= canHealthTimeoutMs); // healthy = a frame within canHealthTimeoutMs (1000 ms)
    hasCANHaldex = (lastHaldexMs != 0) && ((now - lastHaldexMs) <= canHealthTimeoutMs);

    // Fail safe on signal loss: parseCAN only ever overwrites these on frame
    // arrival, so on bus loss they latch their last value forever. In
    // standalone that means synthesizing lock from stale speed/throttle (and a
    // stale ESP/hazard force flag holding a force mode on) indefinitely. Zero
    // them once the health timeout declares the bus dead so the speed/throttle
    // gates and force triggers see "no input" instead of the last frame.
    // lastChassisMs != 0 keeps the boot state (never seen a frame) as-is.
    if (!hasCANChassis && lastChassisMs != 0)
    {
      receivedVehicleSpeed = 0;
      receivedPedalValue = 0;
      tcForceModeFlag = false;
      hazardForceModeFlag = false;
      isABSValid = false;
      absBrakingFromCAN = false;  // no ABS frames = no ABS braking release latched on
      kugaCarTorqueCeiling = 0xFFFF; // V11.00.11: no car ESP ceiling either
      kugaCar211Valid = false;       // V11.00.13: and no car 0x211 to build our OEM lock request frame on
      lrCar20AValid = lrCar2B5Valid = lrCar250Valid = false; // V11.00.13 Land Rover: no car lock request frames to build on either
      brakeFromCAN = false;       // same for the brake pedal...
      handbrakeFromCAN = false;   // ...and the handbrake
    }
    if (!hasCANHaldex && lastHaldexMs != 0)
    {
      receivedHaldexEngagement = 0; // stale engagement would freeze telemetry and poison a running learn
    }

    if (hasCANChassis || hasCANHaldex)
      everSawCANThisSession = true; // real bus seen: bench mode (if on) stops holding WiFi up from here on

    // Low-power WiFi management
    // Standalone: Haldex bus fps. OEM: chassis bus fps.
    //
    // LP_WATCHING : no clients + canActive false for watchMs -> shut WiFi+LED -> LP_SLEEPING
    // LP_SLEEPING : canActive -> restore WiFi -> LP_WATCHING
    //               CPU auto-sleeps via esp_pm_configure in main.cpp when FreeRTOS is idle.
    //
    // Aggressive add-on (canSleepAggressive=true): while LP_SLEEPING we also
    // put the CAN transceivers in standby and suspend the background
    // periodic tasks. A GPIO ISR on CAN_RX is the only wake path - the moment
    // bus activity returns, the falling edge on CAN_RX fires the ISR and brings
    // everything back.
    {
      // Compute frames-per-second once per second from the running frame counters.
      bool fpsUpdated = false;
      if ((now - lpLastFpsCheck) >= 1000UL)
      {
        fpsUpdated = true;
        lpChassisFps = lpChassisFrameCount - lpLastChassisSnap;
        lpHaldexFps = lpHaldexFrameCount - lpLastHaldexSnap;
        lpLastChassisSnap = lpChassisFrameCount;
        lpLastHaldexSnap = lpHaldexFrameCount;
        lpLastFpsCheck = now;
        if (lpState == LP_SLEEPING)
        {
          DEBUG("LP_SLEEPING: chassis=%lu fps  haldex=%lu fps  threshold=%u  standalone=%d  clients=%d",
                (unsigned long)lpChassisFps, (unsigned long)lpHaldexFps,
                (unsigned)lpWakeThresholdFps, (int)isStandalone,
                (int)WiFi.softAPgetStationNum());
        }
        else
        {
          DEBUG("LP_WATCHING: chassis=%lu fps  haldex=%lu fps  threshold=%u  standalone=%d  clients=%d  noClientSince=%lu  kl15=%d  sleepCal=%u %us",
                (unsigned long)lpChassisFps, (unsigned long)lpHaldexFps,
                (unsigned)lpWakeThresholdFps, (int)isStandalone,
                (int)WiFi.softAPgetStationNum(),
                lpNoClientsSince ? (unsigned long)(now - lpNoClientsSince) : 0UL,
                (int)ignitionOn(), (unsigned)sleepCalState, (unsigned)sleepCalSecs);
        }
      }

      // "No clients" = nobody joined to our AP AND no browser polling the UI.
      // The second half covers a phone/laptop reaching us through the home
      // router (bridge mode), which softAPgetStationNum() can't see - without
      // it the controller could switch WiFi off in the middle of an OTA update
      // done over the bridge on the bench. An upload in progress always holds.
      const bool noClients = (WiFi.softAPgetStationNum() == 0) && (WiFi.getMode() != WIFI_OFF) && !otaWebClientActive();
      // Standalone: Haldex fps >= fixed 50 fps threshold.
      // OEM: chassis fps >= lpWakeThresholdFps (UI slider, default 50).
      const bool canActive = isStandalone ? (lpHaldexFps >= 50U)
                                          : (lpChassisFps >= lpWakeThresholdFps);
      // Bench mode: with no real CAN seen this session, behave as if the bus
      // were active so LP_WATCHING never sleeps. The instant traffic appears
      // (everSawCANThisSession latches) this stops applying.
      const bool benchHold = benchMode && !everSawCANThisSession;

      // Sleep auto-setup: hold sleep off until the parked bus has been measured once.
      const bool sleepCalHold = (sleepCalState == SLEEP_CAL_ARMED) && !isStandalone;
      if (sleepCalHold && fpsUpdated)
        sleepCalTick(noClients);

      switch (lpState)
      {
      case LP_WATCHING:
        // canSleepEnabled is the UI toggle: it used to gate only the CPU
        // frequency scaling in main.cpp, never this WiFi shutdown, so turning
        // it off did nothing visible (PR #39 fix).
        if (canSleepEnabled && noClients && !canActive && !benchHold && !sleepCalHold)
        {
          if (lpNoClientsSince == 0)
            lpNoClientsSince = now;
#if debugCANSleep
          if ((now - lpNoClientsSince) >= 2000UL)
#else
          if ((now - lpNoClientsSince) >= lowPowerWatchMs)
#endif
          {
            lowPowerMode = true;
            lpState = LP_SLEEPING;
            lpAwakeSinceMs = now;
            pmAllowLightSleep(true);
            DEBUG("Low power: no clients + CAN idle (%lu fps) - shutting down WiFi+LED%s",
                  (unsigned long)(isStandalone ? lpHaldexFps : lpChassisFps),
                  canSleepAggressive ? " (deep park once both buses are silent)" : "");
            strip.setLedColorData(ledChannel, 0, 0, 0);
            strip.show();
            // Aggressive: park the background periodic tasks. The transceivers are
            // left to lpDeepPark(), which only runs once both buses are silent.
            if (canSleepAggressive)
            {
              lpSuspendBackgroundTasks();
            }
          }
        }
        else
        {
          lpNoClientsSince = 0;
        }
        break;

      case LP_SLEEPING:
        if (canActive)
        {
          // Ensure transceivers are back to normal before we re-enable WiFi/IO.
          lpSetTransceiverStandby(false);
          lpResumeBackgroundTasks();
          pmAllowLightSleep(false);
          lowPowerMode = false;
          lpNoClientsSince = 0;
          lpState = LP_WATCHING;
          DEBUG("Low power: CAN active (%lu fps, threshold %u) - restoring WiFi",
                (unsigned long)(isStandalone ? lpHaldexFps : lpChassisFps),
                (unsigned)lpWakeThresholdFps);
          rebootWiFi = true;
        }
        else if (canSleepAggressive)
        {
          // Some traffic below the wake threshold (a parked car's heartbeat, a module
          // waking the bus for a moment): stay bridged, CPU auto-sleeping between
          // frames. Both buses silent long enough: deep park until the next frame.
          if (lpParkAllowed(now))
          {
            lpDeepPark(); // blocks until traffic, returns with the bridge live
            // The time asleep belongs to no rate window: start a fresh one, so the
            // first fps reading after a wake covers a whole second of live bus.
            const uint32_t t = millis();
            lpAwakeSinceMs = t;
            lpLastFpsCheck = t;
            lpLastChassisSnap = lpChassisFrameCount;
            lpLastHaldexSnap = lpHaldexFrameCount;
          }
        }
        else if (lpTasksSuspended)
        {
          // Aggressive was switched off while sleeping.
          lpResumeBackgroundTasks();
        }
        // Between parks the CPU auto-sleeps via esp_pm_configure(light_sleep_enable=true) in main.cpp.
        break;
      }
    }

    // Analyzer mode: keep buttons + CAN recovery, but skip brake/handbrake IO outputs.
    if (analyzerMode)
    {
      canBusRecovery();

      vTaskDelay(updateTriggersRefresh / portTICK_PERIOD_MS);
      continue;
    }

    btnMode.processSyncEvents();     // Only required if using sync events
    btnModeExt.processSyncEvents(); // Only required if using sync events

    handbrakeSignalActive = digitalRead(gpioHbIn);
    brakeSignalActive = digitalRead(gpioBrakeIn);

    if (followHandbrake)
    {
      bool hbOut = invertHandbrake ? !handbrakeSignalActive : handbrakeSignalActive;
      digitalWrite(gpioHbOut, hbOut);
      handbrakeActive = hbOut;
    }
    else
    {
      digitalWrite(gpioHbOut, LOW);
      handbrakeActive = false;
    }

    if (followBrake)
    {
      bool brakeOut = invertBrake ? !brakeSignalActive : brakeSignalActive;
      digitalWrite(gpioBrakeOut, brakeOut);
      brakeActive = brakeOut;
    }
    else
    {
      digitalWrite(gpioBrakeOut, LOW);
      brakeActive = false;
    }

    // Poll both controllers and drive the bus-off recovery state machine.
    canBusRecovery();

    if (!lowPowerMode)
    {
      switch (state.mode)
      {
      case 0:
        strip.setLedColorData(ledChannel, ledBrightness, 0, 0); // red
        break;
      case 1:
        strip.setLedColorData(ledChannel, 0, ledBrightness, 0); // green
        break;
      case 2:
        strip.setLedColorData(ledChannel, 0, 0, ledBrightness); // blue
        break;
      case 3:
      {
        // neon pink
        uint8_t r = (uint8_t)((255 * ledBrightness) / 255); // 255
        uint8_t g = (uint8_t)((16 * ledBrightness) / 255);
        uint8_t b = (uint8_t)((240 * ledBrightness) / 255);
        strip.setLedColorData(ledChannel, r, g, b); // scaled with brightness
        break;
      }
      case 4:
        strip.setLedColorData(ledChannel, 0, ledBrightness, ledBrightness); // cyan
        break;
      case 5:
        strip.setLedColorData(ledChannel, ledBrightness, ledBrightness, ledBrightness); // white
        break;
      }
      strip.show(); // Update the LED strip to reflect the new colour settings
    }

    // While deep parked this task sits inside lpDeepPark(); otherwise the normal
    // refresh. (The 2 s notification wait the old edge ISRs used is gone with them.)
    vTaskDelay(updateTriggersRefresh / portTICK_PERIOD_MS);
  }
}
