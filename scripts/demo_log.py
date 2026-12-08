#!/usr/bin/env python3
"""Capture the joint Hub + Clip demo over two serial ports into one log.

Reads both serial ports concurrently (one thread each) and writes every line to a
single timestamped text file `demo_logs/YYYY-MM-DD_NNN.txt` (plus stdout),
prefixing each line with `[HUB]` or `[CLIP]` so the whole clip-pairing →
medicine+schedule → intake → close cycle can be followed on one interleaved
timeline.

Options:
    --hub-port PORT    Hub serial port   (auto-detected if omitted)
    --clip-port PORT   Clip serial port  (auto-detected if omitted)
    -b, --baud BAUD    baud rate (default 115200)
    --out-dir DIR      output directory (default demo_logs/)

Auto-detection: the Hub (ESP32 WROOM devkit, a USB-UART bridge) is picked from
usbserial/wchusbserial/slab/ttyUSB-style ports, and the Clip (ESP32-C3 native
USB CDC) from usbmodem/ttyACM-style ports.

Examples:
    .venv/bin/python scripts/demo_log.py
    .venv/bin/python scripts/demo_log.py --hub-port /dev/cu.usbserial-0001 \
                                         --clip-port /dev/cu.usbmodem1101

Requires pyserial (installed in the project .venv).
"""
import argparse
import datetime as dt
import os
import sys
import threading
import time

DEFAULT_OUT_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "demo_logs"))


def next_log_path(out_dir):
    os.makedirs(out_dir, exist_ok=True)
    date = dt.date.today().isoformat()   # YYYY-MM-DD
    n = 1
    while True:
        path = os.path.join(out_dir, f"{date}_{n:03d}.txt")
        if not os.path.exists(path):
            return path
        n += 1


def find_port(kind):
    """Return (device, candidates) for the given `kind` ("hub" or "clip").

    Picks the most likely real MCU serial port for that device, skipping macOS
    pseudo-ports (debug-console, Bluetooth). Returns (None, ports) when nothing
    looks like a real USB-serial device of that kind.
    """
    from serial.tools import list_ports
    ports = list(list_ports.comports())

    def is_real(p):
        blob = (p.device + " " + (p.description or "")).lower()
        for junk in ("debug-console", "bluetooth", "incoming-port", "nrf"):
            if junk in blob:
                return False
        return True

    real = [p for p in ports if is_real(p)]
    if not real:
        return None, ports

    if kind == "hub":
        # ESP32 WROOM devkit: USB-UART bridge (CP210x / CH340 / FTDI).
        good = ("usbserial", "wchusbserial", "slab", "ttyusb")
    else:  # clip
        # ESP32-C3 (DFRobot Beetle): native USB CDC.
        good = ("usbmodem", "ttyacm")

    def score(p):
        name = p.device.lower()
        return 0 if any(g in name for g in good) else 1

    real.sort(key=score)
    return real[0].device, real


def reader_loop(ser, prefix, lock, f, stop):
    """Drain one serial port, stamping each line with timestamp + [PREFIX]."""
    last = time.time()
    warned = False
    while not stop.is_set():
        try:
            raw = ser.readline()
        except Exception:
            break
        if not raw:
            if not warned and time.time() - last > 8.0:
                print(f"WARNING: no data on {ser.port} for 8 s "
                      "(wrong port, or board not flashed?)", file=sys.stderr)
                warned = True
            continue
        last = time.time()
        text = raw.decode("utf-8", "replace").rstrip("\r\n")
        if not text:
            continue
        stamped = f"{dt.datetime.now().isoformat(timespec='milliseconds')} [{prefix}] {text}"
        with lock:
            print(stamped, flush=True)
            f.write(stamped + "\n")
            f.flush()


def resolve_port(args_port, kind, label):
    if args_port is not None:
        return args_port
    found, candidates = find_port(kind)
    if found is None:
        print(f"no usable {label} serial port found; pass --{kind}-port PORT",
              file=sys.stderr)
        for p in candidates:
            print(f"  {p.device}  ({p.description or '?'})", file=sys.stderr)
        return None
    print(f"auto-detected {label} port: {found}")
    return found


def main():
    try:
        import serial
    except ImportError:
        print("pyserial is required:  .venv/bin/python -m pip install pyserial",
              file=sys.stderr)
        return 1

    ap = argparse.ArgumentParser(description="Log the joint Hub + Clip demo over two serial ports.")
    ap.add_argument("--hub-port", default=None, help="Hub serial port (auto-detected if omitted)")
    ap.add_argument("--clip-port", default=None, help="Clip serial port (auto-detected if omitted)")
    ap.add_argument("-b", "--baud", type=int, default=115200, help="baud rate (default 115200)")
    ap.add_argument("--out-dir", default=DEFAULT_OUT_DIR, help="output directory (default demo_logs/)")
    args = ap.parse_args()

    hub_port = resolve_port(args.hub_port, "hub", "Hub")
    clip_port = resolve_port(args.clip_port, "clip", "Clip")
    if hub_port is None or clip_port is None:
        return 1
    if hub_port == clip_port:
        print("error: --hub-port and --clip-port resolved to the same device "
              f"({hub_port}). Pass explicit --hub-port / --clip-port.", file=sys.stderr)
        return 1

    path = next_log_path(args.out_dir)
    print(f"logging to {path}")
    print("press Ctrl+C to stop")

    stop = threading.Event()
    lock = threading.Lock()

    try:
        with serial.Serial(hub_port, args.baud, timeout=1) as hub_ser, \
             serial.Serial(clip_port, args.baud, timeout=1) as clip_ser, \
             open(path, "a", encoding="utf-8") as f:

            f.write(f"# joint demo log | {dt.datetime.now().isoformat(timespec='seconds')} "
                    f"| hub={hub_port} clip={clip_port} baud={args.baud}\n")
            f.flush()

            threads = [
                threading.Thread(target=reader_loop,
                                 args=(hub_ser, "HUB", lock, f, stop), daemon=True),
                threading.Thread(target=reader_loop,
                                 args=(clip_ser, "CLIP", lock, f, stop), daemon=True),
            ]
            for t in threads:
                t.start()

            try:
                while True:
                    time.sleep(0.5)
            except KeyboardInterrupt:
                pass
    except serial.SerialException as e:
        print(f"serial error: {e}", file=sys.stderr)
        return 1
    finally:
        stop.set()

    print(f"\nstopped. log saved to {path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
