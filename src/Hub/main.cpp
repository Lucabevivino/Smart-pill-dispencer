#include <Arduino.h>
#include <LiquidCrystal.h>
#include <Preferences.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <time.h>
#include "view_management.h"
#include "node_management.h"
#include "protocol.h"
#include "hub_comms.h"
#include "wifi_config.h"
// --- Network / time configuration (edit these) -------------------------------
#define TZ_GMT_OFFSET_SEC  3600    // e.g. +3600 = UTC+1 (CET)
#define TZ_DST_OFFSET_SEC  3600    // daylight saving, 0 if unused

// Server the Hub forwards adherence events to (EDIT: your PC's local IP).
#define HUB_SERVER_URL "http://192.168.2.1:8000"

// Hub demo mode:
//   DEMO_OFF  (0) — normal: forward real clip MSG_TAKEN events to the server.
//   DEMO_COMM (1) — comms check: one GET /api/status at boot, show the result.
//   DEMO_FULL (2) — full demo: after the user pairs a pill via "Add a pill",
//                   simulate the dose time arriving + box opening, then report
//                   the taken dose to the server (+10 s).
//   DEMO_HALF (3) — half-automated: after the user pairs a pill via "Add a pill",
//                   post "taken" (+10 s) then "missed" (+20 s) automatically.
#define DEMO_OFF  0
#define DEMO_COMM 1
#define DEMO_FULL 2
#define DEMO_HALF 3
#define DEMO      DEMO_HALF

// Full-demo cadence: how long after "Add a pill" the hub simulates the dose
// time arriving and the box opening (the taken post fires once).
#define DEMO_FULL_TAKEN_MS 10000

// Half-demo cadence: taken / not-taken posts fire this long after the demo pill
// is created (each once).
#define DEMO_HALF_TAKEN_MS  10000
#define DEMO_HALF_MISSED_MS 20000


// ---------------------------------------------------------------------------
// 1602 parallel (16-pin) HD44780 LCD — 4-bit mode.
//
// LCD pin  1  VSS -> GND
// LCD pin  2  VDD -> +3.3 V (or +5 V — see note below)
// LCD pin  3  Vo  -> wiper of a 10 kOhm contrast pot (VDD..GND)
// LCD pin  4  RS  -> LCD_RS
// LCD pin  5  RW  -> GND
// LCD pin  6  E   -> LCD_EN
// LCD pin 11  D4  -> LCD_D4
// LCD pin 12  D5  -> LCD_D5
// LCD pin 13  D6  -> LCD_D6
// LCD pin 14  D7  -> LCD_D7
// LCD pin 15  A   -> VDD through a resistor (backlight anode)
// LCD pin 16  K   -> GND (backlight cathode)
//
// NOTE: this is a 3.3 V MCU. The module usually works at 3.3 V VDD (adjust the
// contrast pot); if you power it at 5 V instead, level-shift RS/E/D4-D7 up to
// 5 V logic.
// ---------------------------------------------------------------------------
#define LCD_RS  23
#define LCD_EN  22
#define LCD_D4  21
#define LCD_D5  19
#define LCD_D6  18
#define LCD_D7  4

#define LCD_COLS 16
#define LCD_ROWS 2

#define VIEW_1 "List of pills"
#define VIEW_2 "Add a pill"
#define VIEW_3 "Refill a pill"
#define VIEW_4 "Remove a pill"
#define VIEW_5 "Daily schedule"

// Navigation buttons (active-low: button -> GND, internal pull-up).
#define BUTTON_UP      13   // previous view / go back (inside a view)
#define BUTTON_DOWN    14   // next view
#define BUTTON_SELECT  12    // enter the highlighted view


#define MAX_NAME_LEN 16

// A clip reporting a battery voltage (in millivolts) below this is shown as a
// low-battery warning on the LCD. A single-cell LiPo is ~4200 mV fully charged
// and ~3300 mV when nearly empty; tune to your cells/divider.
#define BATTERY_LOW_MV 3300

// day_schedule / week_schedule come from protocol.h (shared with the Clip).

struct pill_data {
    char name[MAX_NAME_LEN + 1];   // nickname + terminator
    uint8_t taken;
    uint8_t missed;
    uint8_t total;
    uint8_t remaining;
    uint8_t node_id;               // 1-based clip id (0 = unassigned)
    week_schedule schedule;
};

const char* const DAY_NAMES[DAYS_PER_WEEK] =
    {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};

pill_data* pill_list = NULL;
pill_data  pending_pill;   // pill assembled during "Add a pill", before node association
int pill_registered = 0;

// --- Pill list persistence (NVS via Preferences) ---
// The whole contiguous pill_list array is stored as one blob plus a count so it
// survives a hub reboot. `pill_data` has no padding (all members are byte-sized
// or packed), so the raw struct round-trips cleanly.

void pill_list_save(void) {
    Preferences prefs;
    if (!prefs.begin("pills", false)) {
        return;
    }
    prefs.putInt("cnt", pill_registered);
    if (pill_registered > 0) {
        prefs.putBytes("list", pill_list, pill_registered * sizeof(pill_data));
    } else {
        prefs.remove("list");   // drop a stale blob when the list empties
    }
    prefs.end();
}

void pill_list_load(void) {
    Preferences prefs;
    if (!prefs.begin("pills", true)) {
        return;
    }
    int n = prefs.getInt("cnt", 0);
    // Sanity: at most one pill per clip slot, so an out-of-range count is corrupt.
    if (n < 0 || n > MAX_NODES) {
        n = 0;
    }
    if (n == 0) {
        free(pill_list);
        pill_list = NULL;
        pill_registered = 0;
        prefs.end();
        return;
    }

    pill_data* grown = (pill_data*)realloc(pill_list, (size_t)n * sizeof(pill_data));
    if (grown == NULL) {
        prefs.end();
        return;   // out of memory — keep the existing (probably NULL) list
    }
    pill_list = grown;

    size_t got = prefs.getBytes("list", pill_list, (size_t)n * sizeof(pill_data));
    if (got == (size_t)n * sizeof(pill_data)) {
        pill_registered = n;
    } else {
        free(pill_list);
        pill_list = NULL;
        pill_registered = 0;   // size mismatch — don't trust a partial load
    }
    prefs.end();
}

// --- Pill list helpers ---

void pill_list_add(const pill_data* pill) {
    pill_list = (pill_data*)realloc(pill_list, (pill_registered + 1) * sizeof(pill_data));
    pill_list[pill_registered] = *pill;
    pill_registered++;
    pill_list_save();
}

void pill_list_remove(int index) {
    for (int i = index; i < pill_registered - 1; i++) {
        pill_list[i] = pill_list[i + 1];
    }
    pill_registered--;
    pill_list_save();
}

int total_intakes() {
    int total = 0;
    for (int p = 0; p < pill_registered; p++) {
        for (int d = 0; d < DAYS_PER_WEEK; d++) {
            total += pill_list[p].schedule.days[d].count;
        }
    }
    return total;
}

bool intake_at(int idx, int* day, int* hour, int* minute, const char** name) {
    for (int p = 0; p < pill_registered; p++) {
        for (int d = 0; d < DAYS_PER_WEEK; d++) {
            int c = pill_list[p].schedule.days[d].count;
            if (idx < c) {
                *day = d;
                *hour = pill_list[p].schedule.days[d].hours[idx];
                *minute = pill_list[p].schedule.days[d].minutes[idx];
                *name = pill_list[p].name;
                return true;
            }
            idx -= c;
        }
    }
    return false;
}

LiquidCrystal lcd(LCD_RS, LCD_EN, LCD_D4, LCD_D5, LCD_D6, LCD_D7);

// Defined further down; used by the view functions above.
void configure_schedule(week_schedule* schedule);
char read_buttons();
int  select_value(const char* prompt, int value, int min, int max, int step);
bool confirm_yes_no(const char* prompt);
void enter_name(char* out);
int  select_pill(const char* title);

#if DEMO == DEMO_HALF || DEMO == DEMO_FULL
// DEMO_FULL/DEMO_HALF state + helpers. Defined further down (after the HTTP
// helpers), but function2 (Add a pill) needs them to mirror the pill to the
// server and arm the timed demo posts.
static void hub_create_med(const pill_data* pill, uint8_t node_id);
static time_t demo_slot_when(const week_schedule* sched, int i, int add_min);
static uint8_t  demo_node_id = 0;
static uint32_t demo_t0_ms = 0;
static bool demo_taken_sent = false;
static bool demo_missed_sent = false;
static time_t demo_taken_when = 0;   // schedule-derived demo timestamps (see function2)
static time_t demo_missed_when = 0;
#endif

// All view functions share the Menu function-pointer type.
void function1(void* arg1, void* arg2, void* arg3, void* arg4) {
    if (pill_registered == 0) {
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("No pills yet");
        delay(1500);
        return;
    }

    int selected = 0;
    while (true) {
        pill_data* pill = &pill_list[selected];

        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print(pill->name);   // full-width on the first row

        lcd.setCursor(0, 1);
        char line[17];
        snprintf(line, sizeof(line), "Tkn%u Msd%u Lf%u",
                 (unsigned)pill->taken, (unsigned)pill->missed,
                 (unsigned)pill->remaining);
        lcd.print(line);

        char btn = read_buttons();
        if (btn == 'U') {
            selected = (selected - 1 + pill_registered) % pill_registered;
        } else if (btn == 'D') {
            selected = (selected + 1) % pill_registered;
        } else {   // SELECT exits the pill browser
            return;
        }
    }
}

void function2(void* arg1, void* arg2, void* arg3, void* arg4) {
    memset(&pending_pill, 0, sizeof(pending_pill));   // clear a prior aborted add

    // 1) Find a free clip (node) to associate with the new pill.
    int node_id = node_reserve_free();
    if (node_id == 0) {
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("No free clip");
        lcd.setCursor(0, 1);
        lcd.print("Remove a pill");
        return;
    }

    // 2) Make the clip blink so the user knows which box to attach, then wait
    //    for them to clip the box on (SELECT). UP cancels and frees the slot.
    hub_comms_blink(node_id, 10);
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Use the blinking");
    lcd.setCursor(0, 1);
    lcd.print("clip #");
    lcd.print(node_id);
    while (true) {
        char btn = read_buttons();
        if (btn == 'S') {
            break;   // box clipped, continue
        }
        if (btn == 'U') {
            node_release(node_id);   // cancel — don't leave the clip stuck assigned
            return;
        }
    }

    // 3) Pill identity and contents.
    enter_name(pending_pill.name);
    if (pending_pill.name[0] == '\0') {
        snprintf(pending_pill.name, MAX_NAME_LEN + 1, "Clip%d", node_id);
    }
    pending_pill.node_id = (uint8_t)node_id;
    pending_pill.total = (uint8_t)select_value("Pills per box", 30, 1, 99, 1);
    pending_pill.remaining = pending_pill.total;
    pending_pill.taken = 0;
    pending_pill.missed = 0;

    // 4) Configure the pill's weekly schedule.
    configure_schedule(&pending_pill.schedule);

    // 5) Send the node its id, schedule and the current time, then store the
    //    pill in the list.
    if (!hub_comms_assign(node_id, &pending_pill.schedule)) {
        node_release(node_id);
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("Clip offline");
        lcd.setCursor(0, 1);
        lcd.print("Try again");
        return;
    }
    pill_list_add(&pending_pill);

#if DEMO == DEMO_HALF || DEMO == DEMO_FULL
    // Mirror the newly-added pill onto the server, then arm the timed demo
    // posts (DEMO_FULL: taken at +10 s; DEMO_HALF: taken +10 s, missed +20 s).
    hub_create_med(&pending_pill, (uint8_t)node_id);
    demo_node_id = (uint8_t)node_id;
    demo_t0_ms = millis();
    demo_taken_sent = false;
    demo_missed_sent = false;

    // Pick deterministic demo timestamps from today's schedule slice so the
    // server matches a dose regardless of the wall clock: "taken" lands 2 min
    // after the first intake, "missed" 5 min after the last one (skipped when
    // today has fewer than two intakes — a dose can't be both taken and missed).
    {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        int hub_day = (tm.tm_wday + 6) % 7;   // tm_wday 0=Sun..6=Sat -> 0=Mon..6=Sun
        const day_schedule* day = &pending_pill.schedule.days[hub_day];
        demo_taken_when  = day->count > 0  ? demo_slot_when(&pending_pill.schedule, 0, 2) : 0;
        demo_missed_when = day->count >= 2 ? demo_slot_when(&pending_pill.schedule, day->count - 1, 5) : 0;
    }
#endif

    // 6) Confirmation.
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Pill was added!");
}

void function3(void* arg1, void* arg2, void* arg3, void* arg4) {
    int index = select_pill("Refill");
    if (index < 0) return;   // no pills

    pill_data* pill = &pill_list[index];

    // Tell the user to clip the new box onto this pill's blinking clip.
    hub_comms_blink(pill->node_id, 10);
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Clip new box on");
    lcd.setCursor(0, 1);
    lcd.print("clip #");
    lcd.print(pill->node_id);
    while (read_buttons() != 'S') {}   // SELECT = new box clipped

    pill->remaining = pill->total;
    pill->taken = 0;
    pill->missed = 0;
    pill_list_save();

    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Refilled!");
}

void function4(void* arg1, void* arg2, void* arg3, void* arg4) {
    int index = select_pill("Remove");
    if (index < 0) return;   // no pills

    pill_data* pill = &pill_list[index];

    char prompt[17];
    snprintf(prompt, sizeof(prompt), "Remove %s?", pill->name);
    if (!confirm_yes_no(prompt)) {
        return;
    }

    hub_comms_remove(pill->node_id);   // tell the clip it has been removed
    node_release(pill->node_id);       // free the clip slot
    pill_list_remove(index);

    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Removed!");
}

void function5(void* arg1, void* arg2, void* arg3, void* arg4) {
    int total = total_intakes();
    if (total == 0) {
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("No schedule yet");
        return;
    }

    int idx = 0;
    while (true) {
        int day, hour, minute;
        const char* name;
        if (!intake_at(idx, &day, &hour, &minute, &name)) {
            break;   // schedule is empty (shouldn't happen after the total>0 check)
        }

        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print(name);               // full-width on the first row

        char buf[11];
        snprintf(buf, sizeof(buf), "%s %02d:%02d", DAY_NAMES[day], hour, minute);
        lcd.setCursor(0, 1);
        lcd.print(buf);

        char btn = read_buttons();
        if (btn == 'U') {
            idx = (idx - 1 + total) % total;
        } else if (btn == 'D') {
            idx = (idx + 1) % total;
        } else {   // SELECT exits the schedule browser
            return;
        }
    }
}

Menu* setup_views(){

    Menu* view5 = create_view(VIEW_5, function5, NULL);
    Menu* view4 = create_view(VIEW_4, function4, view5);
    Menu* view3 = create_view(VIEW_3, function3, view4);
    Menu* view2 = create_view(VIEW_2, function2, view3);
    Menu* view1 = create_view(VIEW_1, function1, view2);

    return view1;
}

// Find a pill by its clip node id, or NULL.
pill_data* find_pill_by_node(int node_id) {
    for (int i = 0; i < pill_registered; i++) {
        if (pill_list[i].node_id == node_id) {
            return &pill_list[i];
        }
    }
    return NULL;
}

// Schedule source for hub_comms: returns the weekly schedule for an assigned
// node, or NULL. Used to re-ASSIGN a rebooted clip that re-HELLOs after losing
// its RTC schedule on a cold power cycle.
const week_schedule* schedule_for_node(int node_id) {
    pill_data* pill = find_pill_by_node(node_id);
    return pill ? &pill->schedule : NULL;
}

// --- Server forwarding (HTTP POST to the web hub) ---------------------------

// Format an epoch timestamp as a local ISO-8601 string "YYYY-MM-DDTHH:MM:SS"
// (the shape web/server/server.py parses with to_local_naive).
static void format_iso_local(time_t t, char* out, size_t n) {
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, "%Y-%m-%dT%H:%M:%S", &tm);
}

// Format a clip's MAC as an uppercase hex string (no colons) — the stable id the
// server keys clips on. Falls back to "CLIPn" if the node's MAC is unknown.
static void node_id_to_device(uint8_t node_id, char* out, size_t n) {
    uint8_t mac[6];
    if (node_get_mac(node_id, mac)) {
        snprintf(out, n, "%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(out, n, "CLIP%d", (int)node_id);
    }
}

// POST one clip event to the server's /api/clip-events endpoint. Used for both
// real and demo events; a short timeout keeps the main loop responsive.
static void hub_post_clip_event(const char* device_id, int slot_id,
                                const char* clip_state, time_t when) {
    char ts[20];
    format_iso_local(when, ts, sizeof(ts));

    char json[256];
    snprintf(json, sizeof(json),
             "{\"clip_id\":\"%s\",\"device_id\":\"%s\",\"slot_id\":%d,"
             "\"clip_state\":\"%s\",\"sensor_timestamp\":\"%s\"}",
             device_id, device_id, slot_id, clip_state, ts);

    Serial.printf("[hub] POST /api/clip-events %s\n", json);

    HTTPClient http;
    http.setTimeout(3000);
    http.begin(String(HUB_SERVER_URL) + "/api/clip-events");
    http.addHeader("Content-Type", "application/json");
    int code = http.POST(json);
    if (code > 0) {
        Serial.printf("[hub] server replied %d: %s\n", code, http.getString().c_str());
    } else {
        Serial.printf("[hub] POST failed: %s\n", http.errorToString(code).c_str());
    }
    http.end();
}

// One-shot connectivity check: GET /api/status and report the result.
static void hub_check_server(void) {
    Serial.printf("[hub] GET %s/api/status\n", HUB_SERVER_URL);

    HTTPClient http;
    http.setTimeout(3000);
    http.begin(String(HUB_SERVER_URL) + "/api/status");
    int code = http.GET();
    if (code > 0) {
        Serial.printf("[hub] server replied %d: %s\n", code, http.getString().c_str());
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("Server OK");
    } else {
        Serial.printf("[hub] GET failed: %s\n", http.errorToString(code).c_str());
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("Server unreach");
    }
    http.end();
}

#if DEMO == DEMO_HALF || DEMO == DEMO_FULL
// Epoch for "today at today's schedule slot `i`, plus `add_min` minutes". The
// demo taken / missed events claim this timestamp so the server matches a dose
// deterministically instead of depending on the wall clock.
static time_t demo_slot_when(const week_schedule* sched, int i, int add_min) {
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int hub_day = (tm.tm_wday + 6) % 7;   // tm_wday 0=Sun..6=Sat -> 0=Mon..6=Sun
    const day_schedule* day = &sched->days[hub_day];
    tm.tm_hour = day->hours[i];
    tm.tm_min  = day->minutes[i];
    tm.tm_sec  = 0;
    return mktime(&tm) + add_min * 60;
}

// DEMO_FULL/DEMO_HALF: mirror the pill the user just added onto the server, so the timed
// taken / missed posts have a medicine to match. Uses today's schedule slice
// (the hub stores per-day schedules; the server model is one times list + days).
static void hub_create_med(const pill_data* pill, uint8_t node_id) {
    char dev[13];
    node_id_to_device(node_id, dev, sizeof(dev));

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int hub_day = (tm.tm_wday + 6) % 7;   // tm_wday 0=Sun..6=Sat -> schedule index 0=Mon..6=Sun
    const day_schedule* day = &pill->schedule.days[hub_day];

    // Build the "times": ["HH:MM", ...] from today's intake slots.
    char times[64];
    int off = 0;
    off += snprintf(times + off, sizeof(times) - off, "[");
    for (int i = 0; i < day->count; i++) {
        off += snprintf(times + off, sizeof(times) - off, "%s\"%02d:%02d\"",
                        i ? "," : "", (int)day->hours[i], (int)day->minutes[i]);
    }
    snprintf(times + off, sizeof(times) - off, "]");

    char json[256];
    snprintf(json, sizeof(json),
             "{\"clipId\":\"%s\",\"name\":\"%s\",\"times\":%s,\"days\":[%d],\"stock\":%d}",
             dev, pill->name, times, tm.tm_wday, (int)pill->total);

    Serial.printf("[hub] POST /api/hub/medicines %s\n", json);

    HTTPClient http;
    http.setTimeout(5000);
    http.begin(String(HUB_SERVER_URL) + "/api/hub/medicines");
    http.addHeader("Content-Type", "application/json");
    int code = http.POST(json);
    if (code > 0) {
        Serial.printf("[hub] server replied %d: %s\n", code, http.getString().c_str());
    } else {
        Serial.printf("[hub] POST failed: %s\n", http.errorToString(code).c_str());
    }
    http.end();
}
#endif

// Drain adherence events the clips reported and apply them to the pill list /
// display. Called from the button loop and the top of loop() so events are
// handled even while the UI is blocked on a button press.
void handle_hub_events(void) {
    uint8_t type, node_id;
    uint16_t mv;
    while (hub_comms_take_event(&type, &node_id, &mv)) {
        pill_data* pill;
        switch (type) {
        case MSG_TAKEN:
            pill = find_pill_by_node(node_id);
            if (pill != NULL) {
                if (pill->taken < pill->total) {
                    pill->taken++;
                }
                if (pill->remaining > 0) {
                    pill->remaining--;
                }
                Serial.print("[hub] ");
                Serial.print(pill->name);
                Serial.print(" taken (tkn ");
                Serial.print((int)pill->taken);
                Serial.print(", left ");
                Serial.print((int)pill->remaining);
                Serial.println(")");
                pill_list_save();

                // Forward the adherence update to the web server (a "taken"
                // signal = clip_state "opened"). MSG_MISSED is left out: the
                // dashboard derives "missed" from the absence of a taken record.
#if DEMO != DEMO_COMM
                {
                    char dev[13];
                    node_id_to_device(node_id, dev, sizeof(dev));
                    hub_post_clip_event(dev, (int)node_id, "opened", time(NULL));
                }
#endif
            } else {
                Serial.printf("[hub] taken from unknown node #%d\n", (int)node_id);
            }
            break;

        case MSG_MISSED:
            pill = find_pill_by_node(node_id);
            if (pill != NULL) {
                if (pill->missed < 255) {   // saturate instead of wrapping uint8_t
                    pill->missed++;
                }
                Serial.print("[hub] ");
                Serial.print(pill->name);
                Serial.print(" missed (now ");
                Serial.print((int)pill->missed);
                Serial.println(")");
                pill_list_save();
            } else {
                Serial.printf("[hub] missed from unknown node #%d\n", (int)node_id);
            }
            break;

        case MSG_BOX_OPEN:
            Serial.printf("[hub] box open on node #%d\n", (int)node_id);
            lcd.clear();
            lcd.setCursor(0, 0);
            lcd.print("Box open!");
            lcd.setCursor(0, 1);
            lcd.print("Clip #");
            lcd.print((int)node_id);
            // Non-blocking banner: it stays until the next menu redraw (button
            // press / view exit). No delay(), so comms keep pumping meanwhile.
            break;

        case MSG_BATTERY:
            Serial.printf("[hub] node #%d battery %u mV\n", (int)node_id, (unsigned)mv);
            if (mv < BATTERY_LOW_MV) {
                lcd.clear();
                lcd.setCursor(0, 0);
                lcd.print("Low battery!");
                lcd.setCursor(0, 1);
                lcd.print("Clip #");
                lcd.print((int)node_id);
                lcd.print(" ");
                lcd.print((unsigned)mv);
                lcd.print("mV");
                // Non-blocking banner (see MSG_BOX_OPEN above).
            }
            break;
        }
    }

#if DEMO == DEMO_FULL
    // Full demo: the user paired a pill via "Add a pill" (function2), which
    // armed demo_node_id / demo_t0_ms and precomputed demo_taken_when. After
    // DEMO_FULL_TAKEN_MS the hub simulates the dose time arriving and the box
    // opening, then reports the taken dose to the server (once per pairing).
    if (demo_node_id != 0) {
        uint32_t now_ms = millis();
        if (!demo_taken_sent && now_ms - demo_t0_ms >= DEMO_FULL_TAKEN_MS) {
            demo_taken_sent = true;
            if (demo_taken_when != 0) {
                pill_data* pill = find_pill_by_node(demo_node_id);
                if (pill != NULL) {
                    // Simulate the box opening (same banner a real clip's
                    // MSG_BOX_OPEN would show), then report the taken dose.
                    Serial.printf("[hub] demo: dose time arrived, box open for %s\n", pill->name);
                    lcd.clear();
                    lcd.setCursor(0, 0);
                    lcd.print("Box open!");
                    lcd.setCursor(0, 1);
                    lcd.print("Clip #");
                    lcd.print((int)demo_node_id);

                    if (pill->taken < pill->total) pill->taken++;
                    if (pill->remaining > 0) pill->remaining--;
                    pill_list_save();
                    char dev[13];
                    node_id_to_device(demo_node_id, dev, sizeof(dev));
                    hub_post_clip_event(dev, (int)demo_node_id, "opened", demo_taken_when);
                    Serial.printf("[hub] demo: %s taken\n", pill->name);
                }
            }
        }
    }
#endif

#if DEMO == DEMO_HALF
    // Half-automated demo: the user paired a pill via "Add a pill" (function2),
    // which armed demo_node_id / demo_t0_ms and precomputed demo_taken_when /
    // demo_missed_when. 10 s after pairing the hub posts a "taken" dose, and 10 s
    // after that a "missed" dose (both with schedule-derived timestamps).
    if (demo_node_id != 0) {
        uint32_t now_ms = millis();
        if (!demo_taken_sent && now_ms - demo_t0_ms >= DEMO_HALF_TAKEN_MS) {
            demo_taken_sent = true;
            if (demo_taken_when != 0) {
                pill_data* pill = find_pill_by_node(demo_node_id);
                if (pill != NULL) {
                    if (pill->taken < pill->total) pill->taken++;
                    if (pill->remaining > 0) pill->remaining--;
                    pill_list_save();
                    char dev[13];
                    node_id_to_device(demo_node_id, dev, sizeof(dev));
                    hub_post_clip_event(dev, (int)demo_node_id, "opened", demo_taken_when);
                    Serial.printf("[hub] demo: %s taken\n", pill->name);
                }
            }
        }
        if (!demo_missed_sent && now_ms - demo_t0_ms >= DEMO_HALF_MISSED_MS) {
            demo_missed_sent = true;
            if (demo_missed_when != 0) {
                pill_data* pill = find_pill_by_node(demo_node_id);
                if (pill != NULL) {
                    if (pill->missed < 255) pill->missed++;
                    pill_list_save();
                    char dev[13];
                    node_id_to_device(demo_node_id, dev, sizeof(dev));
                    hub_post_clip_event(dev, (int)demo_node_id, "missed", demo_missed_when);
                    Serial.printf("[hub] demo: %s missed\n", pill->name);
                }
            }
        }
    }
#endif
}

// Block until one of the three buttons is pressed and released.
// Returns 'U' (up), 'D' (down) or 'S' (select).
char read_buttons() {
    while (true) {
        hub_comms_loop();   // keep comms alive while the UI blocks on buttons
        handle_hub_events();

        if (digitalRead(BUTTON_UP) == LOW) {
            delay(50);                                      // debounce
            while (digitalRead(BUTTON_UP) == LOW) delay(10); // wait for release
            return 'U';
        }
        if (digitalRead(BUTTON_DOWN) == LOW) {
            delay(50);
            while (digitalRead(BUTTON_DOWN) == LOW) delay(10);
            return 'D';
        }
        if (digitalRead(BUTTON_SELECT) == LOW) {
            delay(50);
            while (digitalRead(BUTTON_SELECT) == LOW) delay(10);
            return 'S';
        }
        delay(10);
    }
}

// ---------------------------------------------------------------------------
// Schedule-configuration UI — UP/DOWN change a value, SELECT confirms.
// ---------------------------------------------------------------------------

// Adjust an integer value with UP/DOWN (wrapping within [min, max]) and confirm
// with SELECT. The prompt is drawn on line 0, the live value on line 1.
int select_value(const char* prompt, int value, int min, int max, int step) {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print(prompt);

    while (true) {
        lcd.setCursor(0, 1);
        lcd.print("                ");   // clear the 16-char line
        lcd.setCursor(0, 1);
        lcd.print("> ");
        lcd.print(value);

        char btn = read_buttons();
        if (btn == 'U') {
            value += step;
            if (value > max) value = min;
        } else if (btn == 'D') {
            value -= step;
            if (value < min) value = max;
        } else {  // SELECT
            return value;
        }
    }
}

// Ask a yes/no question. UP/DOWN toggles the answer, SELECT confirms.
bool confirm_yes_no(const char* prompt) {
    bool answer = true;
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print(prompt);

    while (true) {
        lcd.setCursor(0, 1);
        lcd.print("                ");
        lcd.setCursor(0, 1);
        lcd.print(answer ? "Yes" : "No");

        char btn = read_buttons();
        if (btn == 'U' || btn == 'D') {
            answer = !answer;
        } else {  // SELECT
            return answer;
        }
    }
}

// Enter a nickname of up to MAX_NAME_LEN chars. Each slot is cycled with
// UP/DOWN; SELECT advances to the next slot and, after the last one, finishes.
// Trailing spaces are trimmed.
void enter_name(char* out) {
    static const char charset[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ";
    const int charset_len = sizeof(charset) - 1;

    char name[MAX_NAME_LEN + 1];
    for (int i = 0; i < MAX_NAME_LEN; i++) name[i] = ' ';
    name[MAX_NAME_LEN] = '\0';

    int pos = 0;
    while (true) {
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print(name);              // the name fills the 16-char row
        lcd.setCursor(pos, 1);
        lcd.print("^");               // caret under the active character

        char btn = read_buttons();
        if (btn == 'U' || btn == 'D') {
            int idx = 0;
            while (charset[idx] != name[pos]) idx++;
            idx += (btn == 'D') ? 1 : -1;
            if (idx < 0) idx = charset_len - 1;
            if (idx >= charset_len) idx = 0;
            name[pos] = charset[idx];
        } else {   // SELECT
            pos++;
            if (pos >= MAX_NAME_LEN) break;
        }
    }

    int end = MAX_NAME_LEN;
    while (end > 0 && name[end - 1] == ' ') end--;
    for (int i = 0; i < end; i++) out[i] = name[i];
    out[end] = '\0';
}

// Navigate the pill list with UP/DOWN; SELECT returns the chosen index.
// Shows a message and returns -1 if there are no pills.
int select_pill(const char* title) {
    if (pill_registered == 0) {
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("No pills yet");
        delay(1500);
        return -1;
    }

    int selected = 0;
    while (true) {
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print(title);
        lcd.setCursor(0, 1);
        lcd.print(pill_list[selected].name);   // full-width on the second row

        char btn = read_buttons();
        if (btn == 'U') {
            selected = (selected - 1 + pill_registered) % pill_registered;
        } else if (btn == 'D') {
            selected = (selected + 1) % pill_registered;
        } else {   // SELECT
            return selected;
        }
    }
}

// Configure the intake schedule for a single day. `day_abbr` ("Mon", "All", …)
// is prefixed onto each prompt so the user knows which day is being edited.
void configure_day(day_schedule* day, const char* day_abbr) {
    char prompt[17];

    snprintf(prompt, sizeof(prompt), "%s times/day", day_abbr);
    day->count = (uint8_t)select_value(prompt, 1, 0, MAX_INTAKES_PER_DAY, 1);

    for (int i = 0; i < day->count; i++) {
        snprintf(prompt, sizeof(prompt), "%s d%d hour", day_abbr, i + 1);
        day->hours[i] = (uint8_t)select_value(prompt, 8, 0, 23, 1);

        snprintf(prompt, sizeof(prompt), "%s d%d min", day_abbr, i + 1);
        day->minutes[i] = (uint8_t)select_value(prompt, 0, 0, 55, 5);
    }

    // Zero the unused slots so no stale bytes ride over the wire to the clip.
    for (int i = day->count; i < MAX_INTAKES_PER_DAY; i++) {
        day->hours[i] = 0;
        day->minutes[i] = 0;
    }
}

// Configure a full week. If every day shares the same schedule it is entered
// once and copied across all seven days; otherwise each day is edited in turn.
void configure_schedule(week_schedule* schedule) {
    if (confirm_yes_no("Same every day?")) {
        day_schedule common = {0};
        configure_day(&common, "All");
        for (int d = 0; d < DAYS_PER_WEEK; d++) {
            schedule->days[d] = common;
        }
    } else {
        for (int d = 0; d < DAYS_PER_WEEK; d++) {
            configure_day(&schedule->days[d], DAY_NAMES[d]);
        }
    }
}

// Draw the highlighted view on the bottom row.
void show_selected(Menu* views[], int count, int selected) {
    lcd.setCursor(0, 1);
    lcd.print("                ");   // clear the 16-char line
    lcd.setCursor(0, 1);
    lcd.print(">");
    lcd.print(views[selected]->title);
}

// Inside a view: wait for the "back" gesture (UP) to return to the menu.
// SELECT is left free for future in-view actions.
void wait_for_back() {
    while (true) {
        if (read_buttons() == 'U') {
            return;
        }
        // DOWN and SELECT do nothing inside a view for now.
    }
}

// Navigate the views with UP/DOWN and enter the highlighted view with SELECT.
void navigate_views(Menu* head) {
    // Flatten the linked list into an array for indexing.
    Menu* views[MAX_ROWS];
    int count = 0;
    for (Menu* m = head; m != NULL && count < MAX_ROWS; m = m->next) {
        views[count++] = m;
    }
    if (count == 0) {
        return;
    }

    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Select a view");

    int selected = 0;
    show_selected(views, count, selected);

    while (true) {
        char btn = read_buttons();

        if (btn == 'U') {
            selected = (selected - 1 + count) % count;
            show_selected(views, count, selected);
        } else if (btn == 'D') {
            selected = (selected + 1) % count;
            show_selected(views, count, selected);
        } else {  // 'S' -> enter the highlighted view
            views[selected]->function(NULL, NULL, NULL, NULL);
            wait_for_back();

            // Back in the menu: restore the header + highlight.
            lcd.clear();
            lcd.setCursor(0, 0);
            lcd.print("Select a view");
            show_selected(views, count, selected);
        }
    }
}

Menu* menu_head = NULL;

void setup() {
    Serial.begin(115200);

    node_restore();       // reload clip registry from NVS (survives reboot)
    pill_list_load();     // reload pill list from NVS

    // Reconcile the clip registry with the pill list (the source of truth). A
    // node can only stay "assigned" while some pill still references it; this
    // frees nodes left reserved by an interrupted "Add a pill" (e.g. a reset
    // before the pill was saved).
    for (int id = 1; id <= MAX_NODES; id++) {
        if (node_is_assigned(id) && find_pill_by_node(id) == NULL) {
            node_release(id);
        }
    }

    pinMode(BUTTON_UP, INPUT_PULLUP);     // buttons -> GND, internal pull-up
    pinMode(BUTTON_DOWN, INPUT_PULLUP);
    pinMode(BUTTON_SELECT, INPUT_PULLUP);

    lcd.begin(LCD_COLS, LCD_ROWS);   // initialise in 4-bit mode
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Smart pill");
    lcd.setCursor(0, 1);
    lcd.print("hub ready");
    delay(1500);

    // Bring up WiFi + NTP + ESP-NOW (blocks while connecting).
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Connecting WiFi");
    lcd.setCursor(0, 1);
    lcd.print("Please wait");
    if (!hub_comms_begin(WIFI_SSID, WIFI_PASSWORD,
                         TZ_GMT_OFFSET_SEC, TZ_DST_OFFSET_SEC,
                         15000, 10000)) {
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("Comms failed");
        lcd.setCursor(0, 1);
        lcd.print("Restart hub");
        delay(2000);
    }

    // Let the comms layer re-ASSIGN a rebooted clip from the pill list.
    hub_comms_set_schedule_source(schedule_for_node);

#if DEMO == DEMO_COMM
    hub_check_server();   // one-shot connectivity check; result shown on the LCD
    delay(2000);          // keep the result visible before the menu takes over
#endif

    menu_head = setup_views();
}

void loop() {
    hub_comms_loop();   // beacons, NTP, peer registration, time requests
    handle_hub_events();

    if (menu_head != NULL) {
        navigate_views(menu_head);
    }
}
