#ifndef CLIP_ALARM_H
#define CLIP_ALARM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Pure alert-output driver (RGB LED + passive buzzer). It does NOT know about the
// weekly schedule; the adherence module decides when to start/stop it.
//
// Three alert patterns, chosen by the adherence module:
//   - clip_alarm_start()    two-tone siren: intake prompt / box-left-open warning
//   - clip_alarm_escalate() faster siren:  escalation after a dose goes unheeded
//   - clip_alarm_remind()   gentle chirp:  "please close the box" reminder
//
// LED colours:
//   - green, blinking   alert (siren/escalate/remind) and the identify blink
//   - red, steady       battery low (see clip_alarm_set_battery_low())
// ---------------------------------------------------------------------------

// Configure the alert hardware. `red_pin`/`green_pin`/`blue_pin` are the RGB LED
// anodes (active-high by default — see LED_ON/LED_OFF in clip_alarm.cpp for a
// common-anode LED); `buzzer_pin` is a passive buzzer driven with LEDC PWM.
void clip_alarm_begin(uint8_t red_pin, uint8_t green_pin, uint8_t blue_pin,
                      uint8_t buzzer_pin);

// Start sounding the two-tone siren + blinking LED (idempotent).
void clip_alarm_start(void);

// Start the more urgent escalate pattern (idempotent). Switches pattern in place
// if the siren is already sounding.
void clip_alarm_escalate(void);

// Start the gentle close-box reminder chirp (idempotent).
void clip_alarm_remind(void);

// Stop the current pattern and turn the LED off (idempotent).
void clip_alarm_stop(void);

// True while any alert pattern is sounding.
bool clip_alarm_is_alerting(void);

// Housekeeping — call from loop(). Drives the active pattern non-blockingly,
// and runs the identify-blink (below) while no pattern is sounding.
void clip_alarm_loop(void);

// Boot-time hardware self-test: blinks the LED three times and beeps the buzzer
// once. Blocking, so call it from setup() only.
void clip_alarm_self_test(void);

// Short "paired with hub" confirmation: two green blinks + one beep. Blocking,
// so call it once at pairing (not from a tight loop).
void clip_alarm_paired(void);

// Flash the LED green for `seconds` seconds (hub's "identify" / MSG_BLINK).
// Non-blocking; driven from clip_alarm_loop().
void clip_alarm_blink(uint8_t seconds);

// Show the steady red "battery low" LED. Pass false when the battery is OK (or
// sensing disabled) to return the LED to idle. Green alert/identify output takes
// priority over red while active.
void clip_alarm_set_battery_low(bool low);

#ifdef __cplusplus
}
#endif

#endif // CLIP_ALARM_H
