#include "clip_alarm.h"

#include <Arduino.h>

// --- tuning ---
#define SIREN_HIGH_HZ          950.0   // two-tone ambulance siren
#define SIREN_LOW_HZ           650.0
#define SIREN_HALF_MS          400     // switch tone every 400 ms (siren)
#define URGENT_HALF_MS         150     // faster tone switch (escalate)
#define CHIRP_ON_MS            150     // reminder: short beep…
#define CHIRP_OFF_MS           1500    // …mostly quiet
#define LED_BLINK_MS           250     // LED on/off period (siren + escalate)
#define LEDC_CHANNEL           0
#define LEDC_RESOLUTION_BITS   8

// LED polarity. RGB LEDs are usually common-cathode (active-high, the default),
// but a common-anode LED lights when the pin is LOW — swap these two macros for
// that wiring. All three channels share this polarity.
#define LED_ON  HIGH
#define LED_OFF LOW

typedef enum {
    PAT_SIREN,
    PAT_URGENT,
    PAT_CHIRP
} pattern_t;

static uint8_t red_pin = 0;
static uint8_t green_pin = 0;
static uint8_t blue_pin = 0;
static uint8_t buzzer_pin = 0;

static bool alerting = false;
static bool output_on = false;
static bool battery_low = false;      // steady red while the battery is low

static pattern_t pattern = PAT_SIREN;
static bool siren_high = true;       // which tone of the two-tone siren
static bool chirp_on = true;         // whether the chirp is in its "on" phase
static bool led_on = false;          // green blink phase (alarm + identify)
static uint32_t last_tone_toggle_ms = 0;
static uint32_t last_led_toggle_ms = 0;

// Identify-blink (hub MSG_BLINK). Only drives the LED while no pattern is active.
static uint32_t blink_until_ms = 0;        // 0 = no blink pending
static uint32_t last_blink_toggle_ms = 0;
static bool blink_on = false;

// --- output ---

// Write the RGB channels (they all share the LED_ON/LED_OFF polarity above).
static void set_rgb(bool red, bool green, bool blue) {
    digitalWrite(red_pin,   red   ? LED_ON : LED_OFF);
    digitalWrite(green_pin, green ? LED_ON : LED_OFF);
    digitalWrite(blue_pin,  blue  ? LED_ON : LED_OFF);
}

// Decide the LED colour each loop. Green activity (alarm or identify blink)
// takes priority over the steady low-battery red, which beats off.
static void led_apply(void) {
    if (alerting) {
        set_rgb(false, led_on, false);      // alarm: green, blinking
    } else if (blink_until_ms != 0) {
        set_rgb(false, blink_on, false);    // identify: green, blinking
    } else if (battery_low) {
        set_rgb(true, false, false);        // battery low: steady red
    } else {
        set_rgb(false, false, false);
    }
}

static void pattern_begin(pattern_t p) {
    pattern = p;
    output_on = true;
    alerting = true;

    siren_high = true;
    chirp_on = true;
    led_on = true;
    last_tone_toggle_ms = millis();
    last_led_toggle_ms = millis();

    ledcWriteTone(LEDC_CHANNEL, (p == PAT_CHIRP) ? SIREN_LOW_HZ : SIREN_HIGH_HZ);
}

static void alert_off(void) {
    output_on = false;
    alerting = false;
    led_on = false;
    ledcWrite(LEDC_CHANNEL, 0);   // silence
}

static void alert_update(void) {
    if (!output_on) {
        return;
    }
    uint32_t now = millis();

    if (pattern == PAT_CHIRP) {
        // Gentle reminder: a short low beep, then mostly quiet.
        if (chirp_on) {
            if (now - last_tone_toggle_ms >= CHIRP_ON_MS) {
                chirp_on = false;
                last_tone_toggle_ms = now;
                ledcWrite(LEDC_CHANNEL, 0);
                led_on = false;
            }
        } else if (now - last_tone_toggle_ms >= CHIRP_OFF_MS) {
            chirp_on = true;
            last_tone_toggle_ms = now;
            ledcWriteTone(LEDC_CHANNEL, SIREN_LOW_HZ);
            led_on = true;
        }
    } else {
        uint32_t half = (pattern == PAT_URGENT) ? URGENT_HALF_MS : SIREN_HALF_MS;
        if (now - last_tone_toggle_ms >= half) {
            last_tone_toggle_ms = now;
            siren_high = !siren_high;
            ledcWriteTone(LEDC_CHANNEL, siren_high ? SIREN_HIGH_HZ : SIREN_LOW_HZ);
        }
        if (now - last_led_toggle_ms >= LED_BLINK_MS) {
            last_led_toggle_ms = now;
            led_on = !led_on;
        }
    }
}

// --- public API ---

void clip_alarm_begin(uint8_t red, uint8_t green, uint8_t blue, uint8_t buzzer) {
    red_pin = red;
    green_pin = green;
    blue_pin = blue;
    buzzer_pin = buzzer;

    pinMode(red_pin, OUTPUT);
    pinMode(green_pin, OUTPUT);
    pinMode(blue_pin, OUTPUT);
    set_rgb(false, false, false);

    ledcSetup(LEDC_CHANNEL, (double)SIREN_HIGH_HZ, LEDC_RESOLUTION_BITS);
    ledcAttachPin(buzzer_pin, LEDC_CHANNEL);
    ledcWrite(LEDC_CHANNEL, 0);   // start silent
}

void clip_alarm_start(void) {
    if (output_on && pattern == PAT_SIREN) {
        return;
    }
    pattern_begin(PAT_SIREN);
    Serial.println("[clip] alert on (siren)");
}

void clip_alarm_escalate(void) {
    if (output_on && pattern == PAT_URGENT) {
        return;
    }
    pattern_begin(PAT_URGENT);
    Serial.println("[clip] alert escalated");
}

void clip_alarm_remind(void) {
    if (output_on && pattern == PAT_CHIRP) {
        return;
    }
    pattern_begin(PAT_CHIRP);
    Serial.println("[clip] close-box reminder on");
}

void clip_alarm_stop(void) {
    if (!alerting) {
        return;
    }
    alert_off();
    Serial.println("[clip] alert off");
}

bool clip_alarm_is_alerting(void) {
    return alerting;
}

void clip_alarm_loop(void) {
    // Identify-blink (hub MSG_BLINK). Only drives the LED while no pattern is
    // sounding, so the two never fight over the pin.
    if (blink_until_ms != 0 && !alerting) {
        uint32_t now = millis();
        if (now < blink_until_ms) {
            if (now - last_blink_toggle_ms >= LED_BLINK_MS) {
                last_blink_toggle_ms = now;
                blink_on = !blink_on;
            }
        } else {
            blink_until_ms = 0;
            blink_on = false;
        }
    }

    alert_update();
    led_apply();
}

void clip_alarm_self_test(void) {
    // Green: three quick blinks (the alert/identify colour).
    for (int i = 0; i < 3; i++) {
        set_rgb(false, true, false);
        delay(150);
        set_rgb(false, false, false);
        delay(150);
    }
    // Red: one blink (the low-battery colour).
    set_rgb(true, false, false);
    delay(300);
    set_rgb(false, false, false);
    // Buzzer: one short beep.
    ledcWriteTone(LEDC_CHANNEL, SIREN_HIGH_HZ);
    delay(300);
    ledcWrite(LEDC_CHANNEL, 0);
    Serial.println("[clip] self-test done (green 3x + red 1x + buzzer 1x)");
}

void clip_alarm_paired(void) {
    // Two quick green blinks + a short beep — "paired with hub" confirmation.
    for (int i = 0; i < 2; i++) {
        set_rgb(false, true, false);
        delay(120);
        set_rgb(false, false, false);
        delay(120);
    }
    ledcWriteTone(LEDC_CHANNEL, SIREN_HIGH_HZ);
    delay(200);
    ledcWrite(LEDC_CHANNEL, 0);
    Serial.println("[clip] paired with hub (green 2x + buzzer)");
}

void clip_alarm_blink(uint8_t seconds) {
    if (seconds == 0) {
        return;
    }
    blink_until_ms = millis() + (uint32_t)seconds * 1000UL;
    blink_on = true;
    last_blink_toggle_ms = millis();
    Serial.print("[clip] blink for ");
    Serial.print((int)seconds);
    Serial.println(" s");
}

void clip_alarm_set_battery_low(bool low) {
    battery_low = low;
}
