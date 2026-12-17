#!/usr/bin/env python3
"""Read, measure or store the crystal correction of the JanuszPalkaPro STM32 (IMU board).

The STM32 times IMU samples and the LiDAR PPS with its 280 MHz core clock. Its
crystal error is stored in the STM32's flash with $PCAL and used from the next
boot on:

    rate = 280 MHz * (1 + ppb * 1e-9)     ppb > 0: crystal runs fast

The UART is shared with mandeye_murata_uart_driver, so the service is stopped
while this runs and started again afterwards (needs sudo).

    murata_crystal_cal.py                  # show the stored value
    murata_crystal_cal.py 30000            # store +30000 ppb
    murata_crystal_cal.py 30000 --reset    # store, reset the STM32, show the boot line
    murata_crystal_cal.py --reset          # only reset the STM32 ($PRESET over the UART)
    murata_crystal_cal.py 0                # back to nominal

Measuring against this machine's clock (must be NTP-synced, see chronyc tracking):

    murata_crystal_cal.py --measure 30           # 30 min, print the corrected value
    murata_crystal_cal.py --measure 30 --store   # ... and store it, reset the STM32

While measuring no $PTIME is sent, so the STM32 freewheels on its crystal and
the stored correction. Every IMU packet carries the STM32's timestamp; the
script compares it with the time the packet arrived here. Arrival is always a
bit late (UART, kernel, Python), so per 10 s only the earliest arrival is kept,
and a line fitted through those gives the STM32's rate error against NTP time.
Let the board warm up first (30 min after power-on) and measure for 20-60 min:
internet NTP wanders by ~1 ms, i.e. ~1 ppm over 20 min, ~0.3 ppm over 60 min.
"""
import argparse
import fcntl
import re
import struct
import subprocess
import sys
import termios
import time

import serial

SERVICE = "mandeye_murata_uart_driver"
MAX_PPB = 100000

PKT_FMT = "<BQ3i3iiBB"  # sync 0xAA, timestamp_us, rate[3], acc[3], temp, gps_status, crc8
PKT_LEN = struct.calcsize(PKT_FMT)  # 39
SYNC = 0xAA
GPS_PPS_OK = 0x02  # the STM32 accepted a PPS < 1.1 s ago: someone is sending $PTIME
BIN_S = 10.0

_CRC = []
for _i in range(256):
    _c = _i
    for _ in range(8):
        _c = ((_c << 1) ^ 0x07) & 0xFF if _c & 0x80 else (_c << 1) & 0xFF
    _CRC.append(_c)


def crc8(data):
    c = 0
    for b in data:
        c = _CRC[c ^ b]
    return c


def sentence(body):
    ck = 0
    for c in body.encode():
        ck ^= c
    return ("$%s*%02X\r\n" % (body, ck)).encode()


def read_line(ser, key, timeout):
    """First text line starting with key; the binary IMU stream around it is skipped."""
    buf = bytearray()
    end = time.time() + timeout
    while time.time() < end:
        buf += ser.read(8192)
        i = buf.find(key)
        if i >= 0:
            j = buf.find(b"\r\n", i)
            if j >= 0:
                return buf[i:j].decode(errors="replace")
        del buf[:max(0, len(buf) - 4096)]
    return None


def service_active():
    return subprocess.run(["systemctl", "is-active", "--quiet", SERVICE]).returncode == 0


def reset_stm32(ser):
    """Software reset via $PRESET; prints the boot line. Returns True if the board came back."""
    ser.reset_input_buffer()
    ser.write(sentence("PRESET"))
    if read_line(ser, b"RESET", 1.0) is None:
        print("no RESET reply from the STM32")
        return False
    boot = read_line(ser, b"PCAL ", 5.0)  # "PCAL <ppb> ppb, <cycles> cycles/s" after SCH1 init
    print("after reset:", boot or "no boot line")
    return boot is not None


def query_ppb(ser):
    ser.reset_input_buffer()
    ser.write(sentence("PCAL"))
    reply = read_line(ser, b"PCAL ", 2.0)
    m = re.match(r"PCAL (-?\d+) ppb", reply or "")
    return int(m.group(1)) if m else None


def store_ppb(ser, ppb):
    ser.reset_input_buffer()
    ser.write(sentence("PCAL,%d" % ppb))
    reply = read_line(ser, b"PCAL ", 2.0)
    print(reply or "no reply from the STM32")
    return reply is not None and "ERR" not in reply


# ---- measuring --------------------------------------------------------------------

def chrony_status():
    """(synced, offset_s, skew_ppm, text) from chronyc tracking."""
    try:
        out = subprocess.run(["chronyc", "tracking"], capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.TimeoutExpired):
        return False, None, None, "chronyc not available"
    ref = re.search(r"Reference ID\s*:\s*(\S+)\s*\(([^)]*)\)", out)
    off = re.search(r"System time\s*:\s*([\d.]+) seconds (fast|slow)", out)
    skew = re.search(r"Skew\s*:\s*([\d.]+) ppm", out)
    leap = re.search(r"Leap status\s*:\s*(.+)", out)
    synced = bool(ref and ref.group(1) != "00000000" and leap and leap.group(1).strip() == "Normal")
    offset = float(off.group(1)) * (1 if off.group(2) == "fast" else -1) if off else None
    sk = float(skew.group(1)) if skew else None
    text = "%s, offset %+.3f ms, skew %.3f ppm" % (ref.group(2) if ref else "?", (offset or 0) * 1e3, sk or 0)
    return synced, offset, sk, text


def fit(points):
    """Least-squares line through (t, y); returns slope, its standard error, residual rms."""
    n = len(points)
    mt = sum(p[0] for p in points) / n
    my = sum(p[1] for p in points) / n
    stt = sum((p[0] - mt) ** 2 for p in points)
    slope = sum((p[0] - mt) * (p[1] - my) for p in points) / stt
    res = [p[1] - (my + slope * (p[0] - mt)) for p in points]
    rms = (sum(r * r for r in res) / max(1, n - 2)) ** 0.5
    return slope, rms / stt ** 0.5, rms


def measure(ser, minutes):
    """Rate error of the STM32 clock against this machine's clock, in ppb (+ = STM32 fast)."""
    ser.reset_input_buffer()
    buf = bytearray()
    bins = {}           # bin index -> earliest (arrival - stm32 time), seconds
    temps = []
    t0 = None
    last_ts = None
    restarts = 0
    locked_seen = False
    start = time.time()
    end = start + minutes * 60.0
    settle = start + 3.0  # a lock in progress when the driver stopped ends within ~1 s
    next_report = start + 60.0
    while time.time() < end:
        data = ser.read(65536)
        t_rx = time.time()
        if not data:
            continue
        buf += data
        newest = None
        i = 0
        while i + PKT_LEN <= len(buf):
            if buf[i] == SYNC and crc8(buf[i:i + PKT_LEN - 1]) == buf[i + PKT_LEN - 1]:
                newest = struct.unpack_from(PKT_FMT, buf, i)
                i += PKT_LEN
            else:
                i += 1
        del buf[:i]
        if newest is None or t_rx < settle:
            continue
        ts = newest[1] / 1e6
        temps.append(newest[8] / 100.0)
        # Locked to PPS: its phase is being set from outside, the fit is meaningless
        if newest[9] & GPS_PPS_OK:
            if not locked_seen:
                print("  STM32 is locked to PPS (someone sends $PTIME?): waiting, then starting the fit over")
            locked_seen = True
            bins.clear()
            t0 = None
            last_ts = None
            continue
        if locked_seen:
            locked_seen = False
            restarts += 1
            print("  STM32 freewheeling again, fit restarted")
        # The STM32 time jumped (reset or a $PTIME lock from elsewhere): start over
        if last_ts is not None and not (0 <= ts - last_ts < 1.0):
            restarts += 1
            print("  STM32 time jumped by %+.3f s, starting the fit over" % (ts - last_ts))
            bins.clear()
            t0 = None
        last_ts = ts
        if t0 is None:
            t0 = t_rx
        k = int((t_rx - t0) // BIN_S)
        off = t_rx - ts
        if k not in bins or off < bins[k][1]:
            bins[k] = (t_rx - t0, off)
        if t_rx >= next_report:
            next_report += 60.0
            pts = sorted(bins.values())
            if len(pts) >= 6:
                slope, err, rms = fit(pts)
                print("  %5.1f min  STM32 %+8.0f ppb  (+-%.0f)  scatter %.2f ms  temp %.1f C" % (
                    (t_rx - start) / 60, -slope * 1e9, err * 1e9, rms * 1e3, temps[-1]), flush=True)
    pts = sorted(bins.values())
    if len(pts) < 12:
        return None
    slope, err, rms = fit(pts)
    half = len(pts) // 2
    s1 = fit(pts[:half])[0] if half >= 6 else slope
    s2 = fit(pts[half:])[0] if len(pts) - half >= 6 else slope
    return {
        "ppb": -slope * 1e9, "err": err * 1e9, "rms_ms": rms * 1e3,
        "first_half": -s1 * 1e9, "second_half": -s2 * 1e9,
        "span_min": (pts[-1][0] - pts[0][0]) / 60, "temp": (min(temps), max(temps)),
        "restarts": restarts,
    }


def run_measure(ser, args):
    synced, _, skew, text = chrony_status()
    print("NTP:", text)
    if not synced and not args.force:
        print("this machine's clock is not NTP-synced (chronyc tracking); use --force to measure anyway")
        return False
    if skew is not None and skew > 0.5:
        print("WARNING: chrony's frequency skew is %.1f ppm: NTP hasn't settled yet (takes ~1 h after"
              " sync), so the result is only good to about that much" % skew)
    old = query_ppb(ser)
    if old is None:
        print("no PCAL reply from the STM32")
        return False
    print("stored correction %+d ppb; measuring for %.0f min (no $PTIME, the STM32 freewheels)" % (old, args.measure))
    r = measure(ser, args.measure)
    if r is None:
        print("not enough data")
        return False
    _, _, skew2, text2 = chrony_status()
    # The STM32 runs (1 + e) times too fast with `old`: the crystal is that much
    # faster than `old` assumes.
    new = round((1e9 + old) * (1 + r["ppb"] * 1e-9) - 1e9)
    print()
    print("STM32 clock vs NTP:  %+.0f ppb  (+-%.0f fit, scatter %.2f ms over %.1f min)" % (
        r["ppb"], r["err"], r["rms_ms"], r["span_min"]))
    print("  first half %+.0f ppb, second half %+.0f ppb" % (r["first_half"], r["second_half"]))
    print("  IMU temperature %.1f .. %.1f C" % r["temp"])
    if abs(r["first_half"] - r["second_half"]) > 300:
        if r["temp"][1] - r["temp"][0] > 2.0:
            print("  the halves differ and the temperature changed: the board is probably still warming up")
        else:
            print("  the halves differ at a steady temperature: most likely NTP adjusting this machine's clock")
    print("  NTP at the end: %s" % text2)
    if skew2 is not None and skew2 > 0.5:
        print("  WARNING: NTP skew %.1f ppm limits this result to about +-%.0f ppb" % (skew2, skew2 * 1000))
    if r["restarts"]:
        print("  WARNING: the STM32 time jumped %d time(s); only data after the last jump is used" % r["restarts"])
    print("stored %+d ppb  ->  corrected %+d ppb" % (old, new))
    if abs(new) > MAX_PPB:
        print("corrected value out of range (max +-%d), not storing" % MAX_PPB)
        return False
    if args.store:
        return store_ppb(ser, new) and reset_stm32(ser)
    print("store it with:  %s %d --reset" % (sys.argv[0], new))
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ppb", nargs="?", type=int, help="correction to store, parts per billion (omit to read)")
    ap.add_argument("--reset", action="store_true",
                    help="reset the STM32 ($PRESET) afterwards, so a stored value applies now")
    ap.add_argument("--measure", type=float, metavar="MIN",
                    help="measure the STM32 clock against NTP time for MIN minutes")
    ap.add_argument("--store", action="store_true", help="with --measure: store the result and reset the STM32")
    ap.add_argument("--force", action="store_true", help="with --measure: run even if NTP is not synced")
    ap.add_argument("--port", default="/dev/ttyAMA2")
    ap.add_argument("--baud", type=int, default=921600)
    args = ap.parse_args()
    if args.ppb is not None and abs(args.ppb) > MAX_PPB:
        sys.exit("ppb out of range (max +-%d)" % MAX_PPB)
    if args.measure is not None and (args.ppb is not None or args.reset):
        sys.exit("--measure can't be combined with a value or --reset (use --store)")

    was_running = service_active()
    if was_running:
        subprocess.run(["sudo", "systemctl", "stop", SERVICE], check=True)
    ok = False
    try:
        with serial.Serial(args.port, args.baud, timeout=0.05, exclusive=True) as ser:
            # Also keep the driver out if systemd restarts it meanwhile
            fcntl.ioctl(ser.fileno(), termios.TIOCEXCL)
            if args.measure is not None:
                ok = run_measure(ser, args)
            else:
                ok = True
                if args.ppb is not None or not args.reset:
                    if args.ppb is None:
                        ser.reset_input_buffer()
                        ser.write(sentence("PCAL"))
                        reply = read_line(ser, b"PCAL ", 2.0)
                        print(reply or "no reply from the STM32")
                        ok = reply is not None and "ERR" not in reply
                    else:
                        ok = store_ppb(ser, args.ppb)
                if ok and args.reset:
                    ok = reset_stm32(ser)
                elif ok and args.ppb is not None:
                    print("applies after the next STM32 reset (or run again with --reset)")
    except KeyboardInterrupt:
        print("interrupted")
    finally:
        if was_running:
            subprocess.run(["sudo", "systemctl", "start", SERVICE], check=True)
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
