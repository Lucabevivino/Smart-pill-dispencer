#include <Arduino.h>
#include <time.h>
#include <esp_sleep.h>
#include "clip_comms.h"
#include "clip_alarm.h"
#include "clip_adherence.h"

// ---------------------------------------------------------------------------
// Alert hardware (TEMPORARY — set these to your actual wiring).
//   RGB LED -> CLIP_LED_RED/GREEN/BLUE_PIN (green = alarm + identify blink,
//              red = battery low, blue unused; common-cathode by default — see
//              LED_ON/LED_OFF in clip_alarm.cpp for a common-anode LED)
//   Buzzer  -> CLIP_ALARM_BUZZER_PIN  (passive buzzer, driven by LEDC PWM)
// ---------------------------------------------------------------------------
#define CLIP_LED_RED_PIN       5
#define CLIP_LED_GREEN_PIN     6
#define CLIP_LED_BLUE_PIN      1
#define CLIP_ALARM_BUZZER_PIN  7

// Box sensor input: a handmade reflective-IR pair (emitter + receiver). With the
// box closed the IR reflects back (HIGH); open and nothing reflects (LOW) — see
// clip_adherence.cpp for the open/closed decision. The pin must be ADC-capable
// (GPIO0..GPIO4 on the ESP32-C3; avoid GPIO2, a strapping pin).
#define CLIP_ADHERENCE_SENSOR_PIN 0

// Battery voltage sense. A single-cell LiPo (3.0-4.2 V) exceeds the ESP32-C3's
// ~3.3 V ADC input, so a resistor divider scales it down first; CLIP_BATTERY_DIVIDER
// is the (battery / ADC) ratio used to scale the reading back up (2.0f = 1:1
// divider). CLIP_BATTERY_PIN must be an ADC-capable GPIO (GPIO0..GPIO4; avoid
// strapping pin GPIO2). Set it to 0xFF to disable battery sensing.
// Battery not connected while bench/demo testing on USB power: 0xFF disables
// sensing (the clip then sends no MSG_BATTERY). Set back to 3 when wired.
#define CLIP_BATTERY_PIN      0xFF
#define CLIP_BATTERY_DIVIDER  2.0f

// ---------------------------------------------------------------------------
// Deep sleep. When enabled the clip sleeps between events and wakes for the next
// scheduled intake or the next re-sync (CLIP_RESYNC_INTERVAL_SEC, defined in
// clip_comms.h), whichever is sooner. Enabled in every mode — the demo cycle
// ends in deep sleep and the timer wake is part of what the joint demo traces.
// ---------------------------------------------------------------------------
#define DEEP_SLEEP_ON 1

// Wake from deep sleep when the box is opened (sensor pin goes LOW). Currently
// DISABLED: with the handmade reflective-IR receiver the closed-state pin voltage
// does not reliably stay above the RTC GPIO's LOW threshold once the ADC is
// powered down in deep sleep, so the LOW wake fires spuriously and the clip
// reboot-loops (re-HELLO + paired bip/blink every ~2.3 s). Box-open-out-of-window
// is still caught on the next timer wake by the adherence loop. Re-enable only
// after the sensor is confirmed to hold a solid digital HIGH in deep sleep
// (smaller pulldown / brighter emitter / dedicated pull-up).
#define CLIP_WAKE_ON_BOX_OPEN 0

// Don't bother sleeping for less than this — the wake overhead isn't worth it.
#define CLIP_MIN_SLEEP_SEC 1

// How often to retry a failed re-sync while the hub is unreachable.
#define CLIP_RESYNC_RETRY_MS 30000

// How often to retry a full hub scan while we have no hub. Unassigned clips stay
// awake, so this keeps looking until the hub appears.
#define CLIP_RESCAN_INTERVAL_MS 1000

static bool schedule_loaded = false;

void setup() {
    Serial.begin(115200);
#if CLIP_MODE == CLIP_MODE_REAL
    Serial.println("[clip] === REAL MODE: production schedule + clock + deep sleep ===");
#elif CLIP_MODE == CLIP_MODE_TEST
    Serial.println("[clip] === TEST MODE: full features (deep sleep + clock + time sync), shortened intervals ===");
#elif CLIP_MODE == CLIP_MODE_DEMO
    Serial.println("[clip] === DEMO MODE: real schedule + clock + deep sleep, compressed timers ===");
#endif

    // A timer wake is a full reboot, so setup() runs again. Remember why we woke
    // so we can skip the loud boot self-test on a quiet re-sync wake.
    esp_sleep_wakeup_cause_t wake = esp_sleep_get_wakeup_cause();
#if CLIP_MODE != CLIP_MODE_REAL
    const char* wake_cause = wake == ESP_SLEEP_WAKEUP_TIMER ? "timer (deep-sleep)"
                           : wake == ESP_SLEEP_WAKEUP_GPIO  ? "gpio (box opened)"
                           :                                 "power-on/reset";
    Serial.printf("[clip] wake cause: %s\n", wake_cause);
#endif

    clip_comms_begin();                                  // ESP-NOW + restore persisted hub
    clip_comms_set_battery(CLIP_BATTERY_PIN, CLIP_BATTERY_DIVIDER);
    clip_alarm_begin(CLIP_LED_RED_PIN, CLIP_LED_GREEN_PIN, CLIP_LED_BLUE_PIN,
                     CLIP_ALARM_BUZZER_PIN);

    // Hardware self-test only on a cold boot — don't blink/beep the box on a
    // quiet re-sync wake or a box-open (gpio) wake.
    if (wake != ESP_SLEEP_WAKEUP_TIMER && wake != ESP_SLEEP_WAKEUP_GPIO) {
        clip_alarm_self_test();
    }

    clip_adherence_begin(CLIP_ADHERENCE_SENSOR_PIN);     // box sensor + state machines

    // Re-discover / register. On a deep-sleep wake the hub is remembered (see
    // clip_comms_begin), so find_hub returns immediately; re-registering keeps the
    // hub from pruning us as stale. If that remembered hub no longer answers, drop
    // it so the loop() re-scan can find the real one (it may have changed channel).
    if (clip_comms_find_hub(30000) && !clip_comms_is_registered()) {
        if (clip_comms_register(30000)) {
            clip_alarm_paired();   // confirm pairing: green blink + beep
        } else {
            clip_comms_forget_hub();
        }
    }
}

// Re-anchor the RTC once CLIP_RESYNC_INTERVAL_SEC has elapsed. Runs whether or
// not deep sleep is on, so the re-sync path is testable without sleeping.
static void clip_maybe_resync(void) {
    time_t now = time(NULL);
    if (!clip_comms_is_assigned() || !clip_comms_resync_due(now)) {
        return;
    }

    // Throttle attempts so an unreachable hub doesn't block the loop every pass.
    static uint32_t last_attempt_ms = 0;
    if (millis() - last_attempt_ms < CLIP_RESYNC_RETRY_MS) {
        return;
    }
    last_attempt_ms = millis();
    if (clip_comms_request_time_sync(5000)) {
        clip_comms_send_battery();   // report battery piggybacked on a fresh sync
    }
}

// If we have no hub (never found one, or forgot a stale one), keep scanning until
// we do. find_hub() blocks while it hops channels, so rate-limit the attempts.
static void clip_maybe_rediscover(void) {
    if (clip_comms_is_connected()) {
        return;
    }
    static uint32_t last_scan_ms = 0;
    if (millis() - last_scan_ms < CLIP_RESCAN_INTERVAL_MS) {
        return;
    }
    last_scan_ms = millis();
    if (clip_comms_find_hub(30000) && !clip_comms_is_registered()) {
        if (clip_comms_register(30000)) {
            clip_alarm_paired();   // confirm pairing: green blink + beep
        }
    }
}

// Sleep until the next intake or the next re-sync, whichever comes first. Only
// meaningful once assigned with a valid clock and no intake in progress.
static void clip_maybe_sleep(void) {
#if DEEP_SLEEP_ON
    if (!clip_comms_is_assigned()) {
        return;   // unassigned: stay awake so the hub can discover us
    }
    time_t now = time(NULL);
    if (now < (time_t)1000000000) {
        return;   // clock not synced yet — can't schedule a wake
    }
    if (clip_adherence_active()) {
        return;   // intake in progress: keep watching the sensor
    }

    time_t next_intake = clip_adherence_next_intake(now);   // -1 if none
    time_t next_resync = clip_comms_last_resync_epoch() + CLIP_RESYNC_INTERVAL_SEC;
    time_t wake_at = (next_intake == (time_t)-1) ? next_resync
                     : (next_intake < next_resync ? next_intake : next_resync);

    if (wake_at <= now) {
        return;   // something is due right now — handle it, then sleep next pass
    }
    uint64_t secs = (uint64_t)(wake_at - now);
    if (secs < CLIP_MIN_SLEEP_SEC) {
        return;
    }

    // Give queued adherence events a moment to flush (and be ACKed) before
    // sleeping. They're RTC-backed anyway, so a miss only delays them one wake.
    uint32_t flush_start = millis();
    while (millis() - flush_start < 1500) {
        clip_comms_loop();
    }

    Serial.printf("[clip] sleeping %llu s (wake at %lld)\n",
                  (unsigned long long)secs, (long long)wake_at);
#if CLIP_MODE == CLIP_MODE_DEMO
    Serial.println("[clip] DEMO: deep sleep");
#endif
    Serial.flush();   // let the sleep marker reach the serial monitor first

    // Optionally wake if the box is opened while asleep (sensor pin LOW = open).
    // See CLIP_WAKE_ON_BOX_OPEN above for why this is off by default.
#if CLIP_WAKE_ON_BOX_OPEN
    esp_deep_sleep_enable_gpio_wakeup(1ULL << CLIP_ADHERENCE_SENSOR_PIN,
                                      ESP_GPIO_WAKEUP_GPIO_LOW);
#endif

    esp_sleep_enable_timer_wakeup(secs * 1000000ULL);
    esp_deep_sleep_start();
#endif
}

void loop() {
    clip_comms_loop();                                   // drains MSG_ASSIGN -> RTC + schedule
    clip_maybe_rediscover();                             // keep scanning if no hub yet

    // Re-apply the schedule when it changes (new ASSIGN / REMOVE), and once per
    // boot (a deep-sleep wake restores it from RTC without a new ASSIGN).
    if (clip_comms_take_schedule_changed()) {
        if (clip_comms_is_assigned()) {
            if (clip_adherence_set_schedule(clip_comms_schedule())) {
                // A genuinely new/changed schedule (not a re-ASSIGN of the same
                // one): reset the settled-epoch marker + IR baseline.
                clip_adherence_on_assign();
            }
        } else {
            clip_adherence_set_schedule(NULL);
        }
        schedule_loaded = true;
    } else if (!schedule_loaded) {
        clip_adherence_set_schedule(clip_comms_schedule());   // NULL if not assigned
        schedule_loaded = true;
    }

    // Hub asked this clip to blink (identify the pill box).
    uint8_t blink_sec;
    if (clip_comms_take_blink(&blink_sec)) {
        clip_alarm_blink(blink_sec);
    }

    clip_adherence_loop();                               // box + intake state machines

    // Poll the battery and drive the steady low-battery red LED. Cheap — returns
    // immediately while battery sensing is disabled (CLIP_BATTERY_PIN == 0xFF).
    static uint32_t last_battery_led_ms = 0;
    if (millis() - last_battery_led_ms >= 5000) {
        last_battery_led_ms = millis();
        clip_alarm_set_battery_low(clip_comms_battery_low());
    }

    clip_alarm_loop();                                   // drives the LED/buzzer pattern

    clip_maybe_resync();
    clip_maybe_sleep();
}
