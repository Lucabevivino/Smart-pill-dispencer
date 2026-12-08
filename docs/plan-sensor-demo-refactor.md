# Sensor-backend simplification + single joint demo + closed-confirmation threshold

> Approved plan (2026-12-03). Kept in-repo so it survives across Claude Code sessions.
> Companion capture script: `scripts/demo_log.py`. Log output: `demo_logs/`.

## Context

The firmware currently supports three clip box-sensor backends (simulated, ambient-light
phototransistor, reflective-IR with two polarities) and three/four separate demo modes
(Hub `DEMO_OFF/COMM/FULL/HALF`, Clip `CLIP_MODE_DEMO`). This is more surface than the
hardware actually uses, and the demo modes either talk to the web server or only fake the
clip side on the Hub. The user wants to:

1. Keep **only the handmade reflective-IR** box sensor (drop phototransistor, readymade-IR, and simulated).
2. Replace the demo modes with **one joint demo** that does **not** talk to the server, and
   instead logs the whole workflow (clip pairing → medicine + schedule creation → the full
   pill-consume cycle) to a **txt file** via an external capture script.
3. Add a **~30 s closed-confirmation** threshold so the box must be stably closed before it
   counts as "closed" again.
4. Ensure an **out-of-window box open reminds the user to close** (already largely present;
   will be made explicit and logged).

Confirmed decisions: **manual** demo (DEMO only skips HTTP — no auto-created clip/pill;
pairing stays manual so a clip can run at full functionality), **compressed** timers (~1 min
cycle), **delete** the now-orphaned photodiode bench, **remove** the simulated sensor.

---

## 1. Sensor backend → handmade IR only

File: `lib/clip_adherence/clip_adherence.cpp` (+ `.h` comment)

- Delete `CLIP_SENSOR_SIMULATED`, `CLIP_SENSOR_PHOTOTRANSISTOR`, `CLIP_SENSOR_IR_REFLECTIVE`,
  `CLIP_SENSOR_TYPE`, `CLIP_SENSOR_IR_VARIANT`, `CLIP_SENSOR_IR_READYMADE`,
  `CLIP_SENSOR_LIGHT_THRESHOLD`, `CLIP_SENSOR_SIM_OPEN`.
- Keep `CLIP_SENSOR_REFLECT_THRESHOLD` (1500, fallback) and `CLIP_SENSOR_REFLECT_MARGIN` (500).
- Reduce `sensor_raw_open()` to the handmade rule:
  `raw < (baseline_valid ? closed_baseline - MARGIN : CLIP_SENSOR_REFLECT_THRESHOLD)`.
- `recalibrate_baseline()` loses the `CLIP_SENSOR_TYPE != IR_REFLECTIVE` early-return (always runs).
- `clip_adherence_begin()` loses the simulated conditional (always `analogReadResolution(12)` + `pinMode`).
- Keep `CLIP_SENSOR_DEBUG` (raw-ADC stream for calibration) and the 20 ms debounce unchanged.

## 2. Closed-confirmation threshold

File: `lib/clip_adherence/clip_adherence.cpp` (+ enum in same file)

- Add `#define CLOSED_CONFIRM_MS` per mode: **30000 (real, 30 s)**, 5000 (test), 5000 (demo).
- Add box state `BOX_CONFIRMING_CLOSED` and a `closed_since_ms` millis timestamp.
- Transitions (in `clip_adherence_loop`):
  - `BOX_OPEN` / `BOX_WAITING_FOR_CLOSING` + `!sensor_open` → enter `BOX_CONFIRMING_CLOSED`,
    record `closed_since_ms = ms`.
  - `BOX_CONFIRMING_CLOSED` + `sensor_open` again → back to `BOX_OPEN` (reset `open_since_ms`).
  - `BOX_CONFIRMING_CLOSED` + `ms - closed_since_ms >= CLOSED_CONFIRM_MS` → `BOX_CLOSED`.
- `clip_adherence_active()` already returns `box_state != BOX_CLOSED`, so the clip stays awake
  while confirming (correct — it's still watching the sensor).
- Note: "taken" is still reported on **open**; the confirmation only gates the return to
  idle / deep-sleep, matching the requested cycle (open → closed → …confirm → sleep).

## 3. Out-of-window open → remind to close

This already exists as the "unexpected open" path: `BOX_CLOSED` + `sensor_open` (no active
intake) → `BOX_OPEN` with `open_since_ms`, then after `BOX_OPEN_GRACE_MS` →
`clip_comms_send_box_open()` + `clip_alarm_remind()` → `BOX_WAITING_FOR_CLOSING` (keeps
reminding until closed). Changes:
- Keep the path; add an explicit demo log line so the trace shows "box open outside window →
  reminder".
- (No behavior change otherwise — the reminder already fires.)

## 4. Demo rework — one joint demo, no server

### Hub (`src/Hub/main.cpp`)

- Replace `DEMO_OFF/COMM/FULL/HALF` + `#define DEMO DEMO_OFF` with `#define DEMO 0` (production)
  / `#define DEMO 1` (demo). Delete the `DEMO_FULL_*` / `DEMO_HALF_*` cadence defines.
- Delete `hub_check_server()`, `hub_create_med()`, `demo_slot_when()`, and the demo state
  block (lines ~220-232) — all were demo-only.
- Keep `hub_post_clip_event()` / `node_id_to_device()` / `format_iso_local()` (still needed in
  production), but wrap the `MSG_TAKEN` forward call site in `#if !DEMO` so the demo never
  makes an HTTP call. `HUB_SERVER_URL` stays for production.
- `DEMO 1` only skips the HTTP forward — it does **not** auto-create a clip or pill.
  Pairing a real clip, adding a pill and setting its schedule stay manual (the normal
  "Add a pill" flow), so the demo drives the Hub against a clip running at full
  functionality (`CLIP_MODE_REAL`/`CLIP_MODE_TEST`) with no synthetic "Demo" pill.

### Clip (`lib/clip_comms/clip_comms.h`, `lib/clip_adherence/clip_adherence.cpp`, `src/Clip/main.cpp`)

- Renumber the mode enum and redefine the demo: `CLIP_MODE_REAL 0`, `CLIP_MODE_TEST 1`,
  `CLIP_MODE_DEMO 2` (new: real schedule + clock + deep-sleep, compressed timers, verbose
  logging). All `#if CLIP_MODE == ...` guards are symbolic, so renumbering is mechanical.
- **Remove the old `CLIP_MODE_DEMO` synthetic-intake behavior**: the millis-based
  `intake_window_expired()` and the synthetic `arm_intake()` block in `clip_adherence_loop`
  (~lines 440-509). All modes now use the wall-clock `now_epoch - handled_intake_epoch`
  window and the real `catch_up_missed()` + `find_active_intake()` path.
- Set `DEEP_SLEEP_ON = 1` unconditionally (the demo cycle ends in deep sleep), and make
  `CLIP_RESYNC_INTERVAL_SEC` = 30 s for both TEST and DEMO (3600 only for REAL), so the
  "deepsleep → timer wake" step is observable.
- Timing block becomes (`clip_adherence.cpp`):
  - REAL: window 30 min, grace 15 s, escalate 300 s, closed-confirm 30 s.
  - TEST: window 120 s, grace 5 s, escalate 20 s, closed-confirm 5 s.
  - DEMO: window **60 s**, grace 5 s, escalate 5 s, closed-confirm **5 s**.

## 5. Logging + external capture script

- Clip: add Serial lines in `send_node_event()` (and/or the public
  `clip_comms_send_taken/missed/box_open`) so "queued taken/missed/box-open" is visible
  (currently silent). The ACK line (`[clip] event acked`) already exists.
- Hub/clip demo: emit explicit `[hub] DEMO: …` / `[clip] DEMO: …` markers at each workflow step
  (pairing, medicine + schedule created, assigned, alarm/remind, box closed, box open, taken,
  box closed/confirm, deep sleep).
- New `scripts/demo_log.py` (pyserial, reuse the `.venv`; base on `scripts/ir_logger.py`'s
  `find_port()` + `scripts/photodiode_sample.py`'s threaded `reader_loop`):
  - `--hub-port` / `--clip-port` (auto-detect by usbserial/wchusbserial vs usbmodem if omitted),
    `--baud` (115200), `--out-dir` (`demo_logs/`).
  - Two reader threads → one shared timestamped txt file `demo_logs/YYYY-MM-DD_NNN.txt` +
    stdout, prefixing each line `[HUB]` / `[CLIP]`.

## 6. Delete photodiode bench

- `src/BenchPhotodiode/`
- `scripts/photodiode_analyze.py`, `scripts/photodiode_logger.py`, `scripts/photodiode_run.py`,
  `scripts/photodiode_sample.py`
- `test_logs/photodiode/`
- Remove the `[env:bench-photodiode]` block from `platformio.ini`.
- Keep `src/BenchIR/`, `scripts/ir_*`, and the `[env:bench-ir]` env (handmade-IR calibration).

## 7. Docs

Update `CLAUDE.md`, `test_logs/README.md`, and the root `README` for: handmade-IR-only sensor,
new single `DEMO` flag (Hub) and `CLIP_MODE_REAL/TEST/DEMO` (Clip), closed-confirm threshold,
box-open reminder, removed photodiode bench, and the new `scripts/demo_log.py` + `demo_logs/`.

---

## Files touched

- `lib/clip_adherence/clip_adherence.cpp` (+ `.h` comment) — sensor simplify, closed-confirm, demo timers, remove synthetic-intake demo.
- `lib/clip_comms/clip_comms.h` — mode enum renumber/redefine.
- `lib/clip_comms/clip_comms.cpp` — log adherence-event queues.
- `src/Clip/main.cpp` — `DEEP_SLEEP_ON`, mode banner, demo logging.
- `src/Hub/main.cpp` — `DEMO` flag, delete demo helpers, guard HTTP (no auto-pair).
- `scripts/demo_log.py` — new.
- `platformio.ini`, deleted bench/scripts/logs — photodiode removal.
- `CLAUDE.md`, `test_logs/README.md`, root `README` — docs.

## Verification

1. `pio run -e esp32-wroom-devkitm-1` and `pio run -e esp32-c3-devkitm-1` build clean (with `DEMO=1`
   / `CLIP_MODE_DEMO`).
2. `pio run -e bench-ir -t upload -t monitor` still calibrates the handmade IR sensor (open/closed).
3. Flash both devices, run `.venv/bin/python scripts/demo_log.py`; confirm the txt file traces:
   clip HELLO/register → hub medicine + schedule created + ASSIGN → clip alarm → box open
   (taken) → box closed → closed-confirm (~5 s) → deep sleep (and timer wake on re-sync).
4. Open the box with no intake window and confirm the reminder fires + `[clip] DEMO: box open
   outside window` is logged.
5. Confirm no `POST /api/*` / `GET /api/status` lines appear in the demo log (server untouched).
6. `pio run` (all envs) still enumerates only `esp32-wroom-devkitm-1`, `esp32-c3-devkitm-1`, `bench-ir`.
