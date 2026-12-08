// ---------------------------------------------------------------------------
// IR reflective box-sensor bench — standalone test firmware for the reflective
// IR sensor used as the box open/closed sensor on the clip, now wired exactly
// like the final clip build (pins copied from src/Clip/main.cpp) and driving
// the clip's RGB LED for live open/closed feedback.
//
// Purpose: read the ADC pin at a steady rate, stream the raw value plus rolling
// stats, and light the RGB LED green (closed) / red (open) so the handmade IR
// pair can be exercised by hand while the threshold is tuned. Still deliberately
// self-contained: it does NOT include any project library (no ESP-NOW, no alarm,
// no schedule, no deep sleep) — the RGB LED is driven directly, but with the same
// pins and polarity as lib/clip_alarm/clip_alarm.cpp so the bench behaves like
// the real clip.
//
// Build & flash:
//   pio run -e bench-ir -t upload
//   pio run -e bench-ir -t monitor
//
// Hardware (final clip build — see src/Clip/main.cpp):
//   - Handmade reflective IR pair. The emitter is ALWAYS ON — it is not driven by
//     a GPIO, so this bench has no emitter pin:
//         3V3 -- 220R -- [emitter anode -> cathode] -- GND
//   - Receiver is a reverse-biased photodiode/phototransistor on GPIO0 (ADC1_CH0):
//         GND -- 100k -- anode -- [receiver] -- cathode -- 3V3
//                           |
//                        ADC0 (GPIO0)
//   - RGB LED  red = GPIO5, green = GPIO6, blue = GPIO1  (common-cathode)
//   - Buzzer on GPIO7 (documented here, not driven by this bench)
//
// Sensor polarity: the receiver is reverse-biased, so IR light drives the anode
// (and therefore the ADC) UP — more light = higher reading. With the box CLOSED
// the emitter's IR reflects back onto the receiver -> high ADC -> LED green; with
// the box OPEN nothing reflects -> the 100k pulls the anode to GND -> low ADC ->
// LED red. So `open = raw < threshold`. If your wiring flips this (open = high),
// flip the `open` comparison in loop() and the LED colours swap with it.
//
// Serial output is one CSV line per sample:
//   millis,raw,state,min,max,mean,cycles,threshold
//     raw    0..4095 ADC reading (12-bit) of the reflective sensor
//     state  1 = open (raw < threshold), 0 = closed
//     min/max/mean  rolling over the last WINDOW_SIZE samples of raw
//     cycles number of completed open->closed transitions so far
//     threshold  the open/closed decision level active for this sample
//
// Send "t=<n>" over serial to change the threshold at runtime, e.g. "t=800".
// ---------------------------------------------------------------------------

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

// --- wiring (final clip build — keep in sync with src/Clip/main.cpp) ---
#define SENSOR_PIN         0     // handmade IR receiver anode (reverse-biased), ADC1_CH0
#define LED_RED_PIN        5
#define LED_GREEN_PIN      6
#define LED_BLUE_PIN       1
#define ALARM_BUZZER_PIN   7     // documented; not driven by this bench

// RGB LED polarity. Matches LED_ON/LED_OFF in lib/clip_alarm/clip_alarm.cpp:
// common-cathode (active-high) is the default; swap these two macros for a
// common-anode LED so the bench lights like the real clip.
#define LED_ON   HIGH
#define LED_OFF  LOW

// --- tuning ---
#define OPEN_THRESHOLD     1500  // initial threshold; adjust at runtime with "t=<n>"
#define SAMPLE_INTERVAL_MS 100   // one sample every 100 ms
#define WINDOW_SIZE        64    // rolling-stats window (samples)

static uint16_t threshold = OPEN_THRESHOLD;

static uint16_t window[WINDOW_SIZE];
static uint16_t window_head = 0;   // next write index
static uint16_t window_count = 0;  // valid entries (up to WINDOW_SIZE)

static bool last_open = false;
static uint32_t cycles = 0;        // completed open->closed transitions
static uint32_t last_sample_ms = 0;

// Light feedback on the clip's RGB LED: closed = green (idle), open = red
// (attention). Blue is left off.
static void led_apply(bool open) {
    digitalWrite(LED_RED_PIN,   open  ? LED_ON : LED_OFF);
    digitalWrite(LED_GREEN_PIN, open  ? LED_OFF : LED_ON);
    digitalWrite(LED_BLUE_PIN,  LED_OFF);
}

// Handle a serial command line (terminated by \n or \r). Currently only "t=<n>".
static void handle_command(const char* cmd) {
    if (strncmp(cmd, "t=", 2) == 0) {
        long v = strtol(cmd + 2, NULL, 10);
        if (v >= 0 && v <= 4095) {
            threshold = (uint16_t)v;
            Serial.printf("# threshold set to %u\n", threshold);
        } else {
            Serial.println("# threshold must be 0..4095");
        }
    } else {
        Serial.println("# unknown command (use t=<n>)");
    }
}

void setup() {
    Serial.begin(115200);
    delay(200);   // let the native USB CDC port enumerate before the first print

    analogReadResolution(12);
    pinMode(SENSOR_PIN, INPUT);

    pinMode(LED_RED_PIN, OUTPUT);
    pinMode(LED_GREEN_PIN, OUTPUT);
    pinMode(LED_BLUE_PIN, OUTPUT);

    // LED self-test: green then red, so the RGB wiring is confirmed before the
    // sensor is exercised.
    led_apply(false); delay(300);   // green
    led_apply(true);  delay(300);   // red
    led_apply(false);               // back to idle (closed = green)

    Serial.println("# IR_BENCH_BEGIN");
    Serial.printf("# sensor_pin=%d threshold=%u interval=%ums window=%u\n",
                  SENSOR_PIN, threshold, SAMPLE_INTERVAL_MS, WINDOW_SIZE);
    Serial.println("# led: green = closed, red = open (red=5 green=6 blue=1)");
    Serial.println("# format: millis,raw,state,min,max,mean,cycles,threshold");
    Serial.println("# state = 1 when raw < threshold (open: nothing reflects back)");
    Serial.println("# commands: t=<n> sets the open threshold");
}

void loop() {
    // Drain serial commands (non-blocking).
    static char cmd[32];
    static uint8_t ci = 0;
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\n' || c == '\r') {
            if (ci > 0) {
                cmd[ci] = '\0';
                handle_command(cmd);
                ci = 0;
            }
        } else if (ci < sizeof(cmd) - 1) {
            cmd[ci++] = c;
        }
    }

    uint32_t now = millis();
    if (now - last_sample_ms < SAMPLE_INTERVAL_MS) {
        return;
    }
    last_sample_ms = now;

    int raw = analogRead(SENSOR_PIN);
    bool open = (raw < (int)threshold);   // reflective: open = no reflection = low

    led_apply(open);

    // Rolling window.
    window[window_head] = (uint16_t)raw;
    window_head = (window_head + 1) % WINDOW_SIZE;
    if (window_count < WINDOW_SIZE) {
        window_count++;
    }

    // Completed open->closed transitions.
    if (last_open && !open) {
        cycles++;
    }
    last_open = open;

    int mn = 4095, mx = 0;
    long sum = 0;
    for (uint16_t i = 0; i < window_count; i++) {
        uint16_t v = window[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        sum += v;
    }
    int mean = (window_count > 0) ? (int)(sum / window_count) : 0;

    Serial.printf("%lu,%d,%d,%d,%d,%d,%lu,%u\n",
                  (unsigned long)now, raw, open ? 1 : 0,
                  mn, mx, mean, (unsigned long)cycles, (unsigned)threshold);
}
