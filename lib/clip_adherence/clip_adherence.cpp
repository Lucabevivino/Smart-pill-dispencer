#include "clip_adherence.h"

#include <Arduino.h>
#include <time.h>
#include <string.h>
#include <limits.h>
#include <esp_attr.h>   // RTC_DATA_ATTR

#include "clip_alarm.h"
#include "clip_comms.h"

// ---------------------------------------------------------------------------
// Box sensor: a handmade reflective-IR pair (one IR emitter LED + one IR
// receiver — phototransistor or photodiode — plus two resistors). With the box
// CLOSED a surface sits in front of the sensor and the IR bounces back; OPEN the
// box and nothing reflects, so the return signal disappears. The sensor pin
// itself is configured in src/Clip/main.cpp (CLIP_ADHERENCE_SENSOR_PIN) and
// passed to clip_adherence_begin(); set it to the ADC pin you wired the sensor to.
//
// "Open" is decided against the fixed CLIP_SENSOR_REFLECT_THRESHOLD below. The
// sensor pin must be an ADC-capable GPIO (GPIO0..GPIO4 on the ESP32-C3; avoid
// GPIO2, a strapping pin).
// ---------------------------------------------------------------------------

// ADC thresholds (raw 12-bit, 0..4095). Calibrate against your sensor + wiring:
// temporarily set CLIP_SENSOR_DEBUG to 1 to stream the raw value over serial.
// If your particular sensor/wiring inverts the response (reflection pulls the
// ADC the other way), flip the comparison in sensor_raw_open().
#define CLIP_SENSOR_REFLECT_THRESHOLD 3443  // open when raw reading is below this

// A raw reading must hold steady this long before it is trusted (debounce). A
// real sensor near its threshold flickers; this keeps the state machine from
// chattering between open/closed.
#define CLIP_SENSOR_DEBOUNCE_MS     2

// Print the raw ADC reading (and resulting open state) every ~500 ms to help
// tune the thresholds above. Set back to 0 once the sensor is calibrated.
#define CLIP_SENSOR_DEBUG           0

// --- tuning ---
#if CLIP_MODE == CLIP_MODE_REAL
#define INTAKE_WINDOW_MINUTES   60    // how long the user has to take the pill
#define INTAKE_WINDOW_SECONDS   (INTAKE_WINDOW_MINUTES * 60)
#define BOX_OPEN_GRACE_MS       5000      // wait before flagging a box left open
#define CLIP_ESCALATE_AFTER_SEC 300     // 5 min (design doc) before escalating
#define CLOSED_CONFIRM_MS       30000    // box must stay closed 30 s before "closed"
#elif CLIP_MODE == CLIP_MODE_TEST
#define INTAKE_WINDOW_SECONDS   60          // 1 min window: a pill every minute
#define BOX_OPEN_GRACE_MS       3000        // warn after 3 s left open
#define CLIP_ESCALATE_AFTER_SEC 10          // escalate after 10 s unheeded
#define CLOSED_CONFIRM_MS       3000        // 3 s closed-confirmation
#else   // CLIP_MODE_DEMO
#define INTAKE_WINDOW_SECONDS   60          // 1 min to take the pill (full cycle ~1 min)
#define BOX_OPEN_GRACE_MS       5000        // warn after 5 s left open
#define CLIP_ESCALATE_AFTER_SEC 5           // escalate after 5 s unheeded
#define CLOSED_CONFIRM_MS       5000        // 5 s closed-confirmation
#endif

// --- state ---
typedef enum {
    BOX_CLOSED,
    BOX_WAITING_FOR_OPENING,
    BOX_OPEN,
    BOX_WAITING_FOR_CLOSING,
    BOX_CONFIRMING_CLOSED
} box_state_t;

typedef enum {
    INTAKE_WAITING,
    INTAKE_CONSUMED,
    INTAKE_MISSED
} intake_state_t;

static uint8_t sensor_pin = 0;   // set by clip_adherence_begin()

static box_state_t    box_state    = BOX_CLOSED;
static intake_state_t intake_state = INTAKE_WAITING;

// Epoch (seconds) of the scheduled intake currently being handled, or -1 when
// none. Using epoch instead of week-minute makes each weekly occurrence unique.
static time_t handled_intake_epoch = (time_t)-1;

// Millis at which the current intake's prompt (siren) started — drives the
// escalation timer.
static uint32_t intake_armed_ms = 0;

static uint32_t open_since_ms = 0;

// Millis at which the box last transitioned to closed while confirming (see
// BOX_CONFIRMING_CLOSED). The box must stay closed CLOSED_CONFIRM_MS before it
// counts as "closed" again, so a brief bounce doesn't end the cycle early.
static uint32_t closed_since_ms = 0;

// ---------------------------------------------------------------------------
// RTC-persisted adherence state. Survives deep sleep (but not a power cycle,
// where RTC memory is zeroed and magic == 0 means "nothing remembered"):
//   - last_settled_epoch : every scheduled intake at epoch <= this is settled
//     (consumed, missed, or currently being handled) — used to report MISSED
//     for windows the clip slept straight through.
// ---------------------------------------------------------------------------
#define ADHERENCE_RTC_MAGIC 0x41444852u   // "ADHR"

// Persist the schedule (and its "have a schedule" flag) alongside the settled
// epoch. `have_schedule` must NOT be a RAM-only static: it resets to false on
// every deep-sleep wake (a full reboot), which makes clip_adherence_set_schedule()
// treat an identical re-ASSIGN as a brand-new schedule and re-arm from scratch.
RTC_DATA_ATTR static struct {
    uint32_t magic;
    time_t   last_settled_epoch;
    bool     have_schedule;
    week_schedule schedule;
    uint8_t  crc;
} adherence_rtc = {0};

static uint8_t rtc_checksum(void) {
    uint8_t sum = 0;
    const uint8_t* p = (const uint8_t*)&adherence_rtc.last_settled_epoch;
    size_t n = (const uint8_t*)&adherence_rtc.crc - p;
    while (n--) {
        sum += *p++;
    }
    return sum;
}

static void rtc_save(void) {
    time_t settled = adherence_rtc.last_settled_epoch;
    bool hs = adherence_rtc.have_schedule;
    week_schedule sched = adherence_rtc.schedule;
    // Re-zero so padding bytes covered by the checksum are deterministic.
    memset(&adherence_rtc, 0, sizeof(adherence_rtc));
    adherence_rtc.last_settled_epoch = settled;
    adherence_rtc.have_schedule = hs;
    adherence_rtc.schedule = sched;
    adherence_rtc.magic = ADHERENCE_RTC_MAGIC;
    adherence_rtc.crc   = rtc_checksum();
}

// --- helpers ---

// Immediate (raw) sensor reading, mapped to "box is open". No debounce.
// Handmade reflective IR: CLOSED = HIGH (reflection drives the pin up),
// OPEN = LOW, so "open" = raw < CLIP_SENSOR_REFLECT_THRESHOLD.
static bool sensor_raw_open(void) {
    int raw = analogRead(sensor_pin);
    return raw < CLIP_SENSOR_REFLECT_THRESHOLD;
}

// Debounced sensor state — the value the state machine acts on. A raw reading
// only becomes the reported state after it has held steady for
// CLIP_SENSOR_DEBOUNCE_MS, filtering out electrical noise / mechanical bounce.
static bool debounced_open = false;
static bool debounce_candidate = false;
static uint32_t debounce_since_ms = 0;

static bool sensor_is_open(void) {
    bool raw = sensor_raw_open();
    if (raw != debounce_candidate) {
        debounce_candidate = raw;
        debounce_since_ms = millis();
    }
    if (millis() - debounce_since_ms >= CLIP_SENSOR_DEBOUNCE_MS) {
        debounced_open = debounce_candidate;
    }
    return debounced_open;
}

// Read the local clock (set by clip_comms on MSG_ASSIGN) into `out`. Returns
// false until the RTC has a plausible date, in which case no intake window can
// be evaluated yet.
static bool read_clock(hub_time* out, time_t* out_epoch) {
    time_t now = time(NULL);
    struct tm* t = localtime(&now);
    if (t == NULL || t->tm_year + 1900 < 2000) {
        return false;
    }
    out->year    = (uint16_t)(t->tm_year + 1900);
    out->mon     = (uint8_t)(t->tm_mon + 1);
    out->mday    = (uint8_t)t->tm_mday;
    out->hour    = (uint8_t)t->tm_hour;
    out->min     = (uint8_t)t->tm_min;
    out->sec     = (uint8_t)t->tm_sec;
    out->weekday = (uint8_t)((t->tm_wday + 6) % 7);   // 0 = Monday
    if (out_epoch != NULL) {
        *out_epoch = now;
    }
    return true;
}

// Epoch of "Monday 00:00:00" of the week that `now` falls in (local time).
static time_t monday_epoch_of(const hub_time* now) {
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = (int)now->year - 1900;
    tm.tm_mon  = (int)now->mon - 1;
    tm.tm_mday = (int)now->mday;
    tm.tm_hour = 0;
    tm.tm_min  = 0;
    tm.tm_sec  = 0;
    tm.tm_isdst = 0;
    time_t midnight = mktime(&tm);
    if (midnight == (time_t)-1) {
        return (time_t)-1;
    }
    int weekday = (int)(now->weekday % 7);   // 0 = Monday ... 6 = Sunday
    return midnight - (time_t)weekday * 86400;
}

// Epoch of the scheduled intake whose 30-minute window currently contains
// `now_epoch`, or -1 if none. Picks the most recent one when several overlap.
static time_t find_active_intake(const hub_time* now, time_t now_epoch) {
    time_t monday = monday_epoch_of(now);
    if (monday == (time_t)-1) {
        return (time_t)-1;
    }

    time_t best = (time_t)-1;
    time_t best_delta = INT_MAX;

    for (int d = 0; d < DAYS_PER_WEEK; d++) {
        const day_schedule* ds = &adherence_rtc.schedule.days[d];
        for (int i = 0; i < ds->count && i < MAX_INTAKES_PER_DAY; i++) {
            time_t e = monday
                     + (time_t)d * 86400
                     + (time_t)ds->hours[i] * 3600
                     + (time_t)ds->minutes[i] * 60;
            time_t delta = now_epoch - e;
            if (delta >= 0 && delta < INTAKE_WINDOW_SECONDS && delta < best_delta) {
                best_delta = delta;
                best = e;
            }
        }
    }
    return best;
}

// Report MISSED for any scheduled intake whose window fully elapsed while the
// clip was asleep (or otherwise not watching). `last_settled_epoch` bounds how
// far back we look, so each intake is reported at most once even across reboots.
static void catch_up_missed(const hub_time* now, time_t now_epoch) {
    time_t monday = monday_epoch_of(now);
    if (monday == (time_t)-1) {
        return;
    }

    time_t from   = adherence_rtc.last_settled_epoch;
    time_t cutoff = now_epoch - INTAKE_WINDOW_SECONDS;
    if (cutoff <= from) {
        return;   // nothing new to settle
    }

    // Look back two weeks so a multi-day outage is still reconciled.
    for (int week = -2; week <= 0; week++) {
        time_t base = monday + (time_t)week * 7 * 86400;
        for (int d = 0; d < DAYS_PER_WEEK; d++) {
            const day_schedule* ds = &adherence_rtc.schedule.days[d];
            for (int i = 0; i < ds->count && i < MAX_INTAKES_PER_DAY; i++) {
                time_t e = base
                         + (time_t)d * 86400
                         + (time_t)ds->hours[i] * 3600
                         + (time_t)ds->minutes[i] * 60;
                if (e > from && e <= cutoff) {
                    Serial.printf("[clip] intake missed while asleep (epoch %lld)\n",
                                  (long long)e);
                    clip_comms_send_missed();   // retained if it can't go out yet
                }
            }
        }
    }

    adherence_rtc.last_settled_epoch = cutoff;
    rtc_save();
}

// Mark a freshly detected intake as the one being handled, and record that it is
// settled so catch_up_missed() won't re-report it later.
static void arm_intake(time_t epoch, uint32_t ms) {
    handled_intake_epoch = epoch;
    intake_state = INTAKE_WAITING;
    intake_armed_ms = ms;
    adherence_rtc.last_settled_epoch = epoch;
    rtc_save();
}

// --- public API ---

void clip_adherence_begin(uint8_t pin) {
    sensor_pin = pin;
    analogReadResolution(12);   // thresholds above are expressed on 0..4095
    pinMode(sensor_pin, INPUT); // ADC; analogRead() configures the channel

    // Reset the debounce filter so a stale reading from a previous boot (or a
    // re-begin() after a deep-sleep wake) doesn't survive into this run.
    debounced_open = false;
    debounce_candidate = false;
    debounce_since_ms = 0;

    box_state = BOX_CLOSED;
    intake_state = INTAKE_WAITING;
    handled_intake_epoch = (time_t)-1;
    intake_armed_ms = 0;
    open_since_ms = 0;
    closed_since_ms = 0;

    // Restore (or discard) the RTC-persisted settled epoch.
    if (adherence_rtc.magic != ADHERENCE_RTC_MAGIC ||
        adherence_rtc.crc != rtc_checksum()) {
        memset(&adherence_rtc, 0, sizeof(adherence_rtc));
    }
}

bool clip_adherence_set_schedule(const week_schedule* sched) {
    if (sched == NULL) {
        // Hub removed this clip: reset both state machines.
        clip_alarm_stop();
        box_state = BOX_CLOSED;
        intake_state = INTAKE_WAITING;
        handled_intake_epoch = (time_t)-1;
        intake_armed_ms = 0;
        open_since_ms = 0;
        closed_since_ms = 0;
        adherence_rtc.have_schedule = false;
        memset(&adherence_rtc.schedule, 0, sizeof(adherence_rtc.schedule));
        rtc_save();
        return true;
    }

    // A re-ASSIGN of an identical schedule (the hub re-ASSIGNs on re-HELLO after
    // a deep-sleep wake, ~every CLIP_RESYNC_INTERVAL_SEC) is a re-confirmation,
    // not a change. Reset nothing: resetting would force box_state back to
    // BOX_CLOSED and clear handled_intake_epoch, which (with the box left open,
    // or the same window still active) makes the clip re-arm the current intake
    // and report a duplicate "taken" with no real closed->open edge.
    if (adherence_rtc.have_schedule &&
        memcmp(&adherence_rtc.schedule, sched, sizeof(adherence_rtc.schedule)) == 0) {
        return false;
    }

    // The schedule actually changed: reset both state machines so an interrupted
    // intake or a stale handled epoch can't leak into the new schedule.
    clip_alarm_stop();
    box_state = BOX_CLOSED;
    intake_state = INTAKE_WAITING;
    handled_intake_epoch = (time_t)-1;
    intake_armed_ms = 0;
    open_since_ms = 0;
    closed_since_ms = 0;

    memcpy(&adherence_rtc.schedule, sched, sizeof(adherence_rtc.schedule));
    adherence_rtc.have_schedule = true;
    rtc_save();
    return true;
}

void clip_adherence_on_assign(void) {
    // New pairing: ignore intakes whose window has already fully elapsed, but keep
    // any intake still inside its window (now_epoch - epoch < INTAKE_WINDOW_SECONDS).
    // Backing off one full window matches find_active_intake()'s own candidate range,
    // so an "every minute" schedule set through the slow hub menu doesn't drop its
    // first intake (already a few seconds past by the time the ASSIGN lands) — it
    // still alarms. Intakes older than one window stay skipped, so a fresh pill does
    // not flood "missed" for its whole past schedule.
    time_t now = time(NULL);
    time_t from = (now > (time_t)INTAKE_WINDOW_SECONDS)
                      ? now - (time_t)INTAKE_WINDOW_SECONDS : 0;
    adherence_rtc.last_settled_epoch = from;
    rtc_save();
}

// True once the current intake's window has fully elapsed without an opening.
// Keys off the wall clock (now_epoch - handled_intake_epoch), so the window
// stays correct across deep sleep in every mode.
static bool intake_window_expired(uint32_t ms, time_t now_epoch) {
    (void)ms;
    return now_epoch != (time_t)-1 &&
           now_epoch - handled_intake_epoch >= INTAKE_WINDOW_SECONDS;
}

// True when `epoch` is a scheduled intake we have not armed yet — i.e. its window
// opened after the last intake we settled. Gates every "arm this window" site.
// It must key off the RTC-persisted last_settled_epoch, NOT the RAM-only
// handled_intake_epoch: handled_intake_epoch resets to -1 on every deep-sleep
// wake, so using it would re-arm an already-consumed/missed intake whose window
// is still active, reporting a duplicate taken.
static bool intake_not_settled(time_t epoch) {
    return epoch != (time_t)-1 && epoch > adherence_rtc.last_settled_epoch;
}

void clip_adherence_loop(void) {
#if CLIP_SENSOR_DEBUG
    // Stream the raw ADC value unconditionally so the sensor can be tested and
    // calibrated without a hub or a schedule (the state machine below only runs
    // once a schedule is assigned).
    static uint32_t last_sensor_debug_ms = 0;
    uint32_t now_ms = millis();
    if (now_ms - last_sensor_debug_ms >= 500) {
        last_sensor_debug_ms = now_ms;
        Serial.printf("[clip] sensor raw=%d\n", analogRead(sensor_pin));
    }
#endif

    if (!adherence_rtc.have_schedule) {
        clip_alarm_stop();
        box_state = BOX_CLOSED;
        intake_state = INTAKE_WAITING;
        handled_intake_epoch = (time_t)-1;
        return;
    }

    hub_time now;
    time_t now_epoch;
    if (!read_clock(&now, &now_epoch)) {
        now_epoch = (time_t)-1;   // RTC not set yet — can't evaluate windows
    }
    uint32_t ms = millis();

    // 1) Report any intake whose window the clip slept through, before arming
    //    the next one.
    if (now_epoch != (time_t)-1) {
        catch_up_missed(&now, now_epoch);
    }

    time_t active_epoch = (now_epoch == (time_t)-1)
                              ? (time_t)-1
                              : find_active_intake(&now, now_epoch);

    bool sensor_open = sensor_is_open();

    switch (box_state) {
    case BOX_CLOSED:
        clip_alarm_stop();
        if (intake_not_settled(active_epoch)) {
            // A fresh intake window opened. If the box is already open (left
            // open and the clip just woke for this window), don't count the
            // already-open box as an opening: arm the intake but wait for the
            // box to close first, then prompt — the user must close and reopen
            // to register the take.
            arm_intake(active_epoch, ms);
            if (sensor_open) {
                open_since_ms = ms;
                box_state = BOX_OPEN;
                Serial.println("[clip] intake pending (box already open)");
            } else {
                clip_alarm_start();
                box_state = BOX_WAITING_FOR_OPENING;
                Serial.println("[clip] intake time — waiting for opening");
#if CLIP_MODE == CLIP_MODE_DEMO
                Serial.println("[clip] DEMO: intake time — alarm");
#endif
            }
        } else if (handled_intake_epoch != (time_t)-1 &&
                   intake_state == INTAKE_WAITING &&
                   active_epoch == handled_intake_epoch) {
            // The box just closed after an intake was detected while it was open:
            // prompt for it now that the opening can actually be detected.
            intake_armed_ms = ms;
            clip_alarm_start();
            box_state = BOX_WAITING_FOR_OPENING;
            Serial.println("[clip] box closed — prompting pending intake");
        } else if (sensor_open) {
            // Unexpected open (no active intake window) — start the grace timer.
            open_since_ms = ms;
            box_state = BOX_OPEN;
            Serial.println("[clip] unexpected open");
#if CLIP_MODE == CLIP_MODE_DEMO
            Serial.println("[clip] DEMO: box open outside window — reminder");
#endif
        }
        break;

    case BOX_WAITING_FOR_OPENING:
        if (sensor_open) {
            // Pill taken: report it immediately, then wait for the box to close.
            clip_comms_send_taken();
            intake_state = INTAKE_CONSUMED;
            clip_alarm_stop();
            open_since_ms = ms;
            box_state = BOX_OPEN;
            Serial.println("[clip] pill taken");
#if CLIP_MODE == CLIP_MODE_DEMO
            Serial.println("[clip] DEMO: box open — taken");
#endif
        } else if (intake_window_expired(ms, now_epoch)) {
            // Window expired with no opening: missed intake.
            clip_comms_send_missed();
            intake_state = INTAKE_MISSED;
            clip_alarm_stop();
            box_state = BOX_CLOSED;
            Serial.println("[clip] pill missed");
        } else if (ms - intake_armed_ms >= (uint32_t)CLIP_ESCALATE_AFTER_SEC * 1000UL) {
            // Escalate to the more urgent pattern after the unheeded interval
            // (idempotent).
            clip_alarm_escalate();
        }
        break;

    case BOX_OPEN:
        if (!sensor_open) {
            // Box closed: require it to stay closed for CLOSED_CONFIRM_MS before
            // it counts as "closed" again (guards against a brief bounce).
            clip_alarm_stop();
            box_state = BOX_CONFIRMING_CLOSED;
            closed_since_ms = ms;
            Serial.println("[clip] box closed — confirming");
#if CLIP_MODE == CLIP_MODE_DEMO
            Serial.println("[clip] DEMO: box closed — confirming");
#endif
            break;
        }
        // A pending intake may expire while the box is open. Report it missed
        // BEFORE arming the next window — arm_intake() overwrites
        // handled_intake_epoch, which would silently drop the expiry (the missed
        // count never reaches the hub when the box stays open across windows).
        if (handled_intake_epoch != (time_t)-1 && intake_state == INTAKE_WAITING &&
            intake_window_expired(ms, now_epoch)) {
            clip_comms_send_missed();
            intake_state = INTAKE_MISSED;
            clip_alarm_stop();
            Serial.println("[clip] intake missed (box left open)");
        }
        // A new window may open while the box is open; arm it (and start its
        // siren below) so its expiry is tracked once the current one settles.
        if (intake_not_settled(active_epoch)) {
            arm_intake(active_epoch, ms);
        }
        if (handled_intake_epoch != (time_t)-1 && intake_state == INTAKE_WAITING) {
            // A fresh intake is armed but the box is already open, so its opening
            // edge can't be detected. Keep the intake siren sounding (it beats the
            // box-open reminder) until the box is closed or the window expires —
            // the user must close then reopen to register the take.
            clip_alarm_start();
        } else if (ms - open_since_ms >= BOX_OPEN_GRACE_MS) {
            // Still open after the grace period: warn the hub and remind the user.
            clip_comms_send_box_open();
            clip_alarm_remind();
            box_state = BOX_WAITING_FOR_CLOSING;
            Serial.println("[clip] box left open");
        }
        break;

    case BOX_WAITING_FOR_CLOSING:
        if (!sensor_open) {
            clip_alarm_stop();
            box_state = BOX_CONFIRMING_CLOSED;
            closed_since_ms = ms;
            Serial.println("[clip] box closed — confirming");
#if CLIP_MODE == CLIP_MODE_DEMO
            Serial.println("[clip] DEMO: box closed — confirming");
#endif
            break;
        }
        // Same pending-intake / expiry handling as BOX_OPEN: report an expiring
        // intake missed before a new window arms, then keep the intake siren
        // beating the box-open reminder while a fresh intake is pending.
        if (handled_intake_epoch != (time_t)-1 && intake_state == INTAKE_WAITING &&
            intake_window_expired(ms, now_epoch)) {
            clip_comms_send_missed();
            intake_state = INTAKE_MISSED;
            clip_alarm_stop();
            Serial.println("[clip] intake missed (box left open)");
        }
        if (intake_not_settled(active_epoch)) {
            arm_intake(active_epoch, ms);
        }
        if (handled_intake_epoch != (time_t)-1 && intake_state == INTAKE_WAITING) {
            clip_alarm_start();
        } else {
            clip_alarm_remind();   // idempotent: box left open, no intake pending
        }
        break;

    case BOX_CONFIRMING_CLOSED:
        if (sensor_open) {
            // Box re-opened while confirming: go back to open, restart the grace.
            open_since_ms = ms;
            box_state = BOX_OPEN;
            Serial.println("[clip] box re-opened during closed-confirm");
            break;
        }
        if (ms - closed_since_ms >= CLOSED_CONFIRM_MS) {
            box_state = BOX_CLOSED;
            Serial.println("[clip] box closed (confirmed)");
#if CLIP_MODE == CLIP_MODE_DEMO
            Serial.println("[clip] DEMO: box closed — confirmed");
#endif
        }
        break;
    }
}

// Epoch of "Monday 00:00:00" of the week containing `now_epoch` (local time).
// Mirrors monday_epoch_of() above but derives the week from an epoch directly.
static time_t monday_epoch_from_epoch(time_t now_epoch) {
    struct tm* t = localtime(&now_epoch);
    if (t == NULL) {
        return (time_t)-1;
    }
    struct tm tm = *t;
    int weekday = (tm.tm_wday + 6) % 7;   // 0 = Monday
    tm.tm_hour = 0;
    tm.tm_min  = 0;
    tm.tm_sec  = 0;
    tm.tm_isdst = 0;
    time_t midnight = mktime(&tm);
    if (midnight == (time_t)-1) {
        return (time_t)-1;
    }
    return midnight - (time_t)weekday * 86400;
}

time_t clip_adherence_next_intake(time_t now_epoch) {
    if (!adherence_rtc.have_schedule) {
        return (time_t)-1;
    }
    time_t monday = monday_epoch_from_epoch(now_epoch);
    if (monday == (time_t)-1) {
        return (time_t)-1;
    }

    time_t best = (time_t)-1;
    for (int week = 0; week < 2; week++) {   // this week, then next (wrap)
        time_t base = monday + (time_t)week * 7 * 86400;
        for (int d = 0; d < DAYS_PER_WEEK; d++) {
            const day_schedule* ds = &adherence_rtc.schedule.days[d];
            for (int i = 0; i < ds->count && i < MAX_INTAKES_PER_DAY; i++) {
                time_t e = base
                         + (time_t)d * 86400
                         + (time_t)ds->hours[i] * 3600
                         + (time_t)ds->minutes[i] * 60;
                if (e > now_epoch && (best == (time_t)-1 || e < best)) {
                    best = e;
                }
            }
        }
        if (best != (time_t)-1) {
            break;   // the earliest future intake is in the first week that has one
        }
    }
    return best;
}

bool clip_adherence_active(void) {
    return box_state != BOX_CLOSED;
}
