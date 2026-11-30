#!/usr/bin/env python3
"""Read or store the crystal correction of the JanuszPalkaPro STM32 (IMU board).

The STM32 times IMU samples and the LiDAR PPS with its 280 MHz core clock. Its
crystal error, measured against a GNSS PPS, is stored in the STM32's flash
with $PCAL and used from the next boot on:

    rate = 280 MHz * (1 + ppb * 1e-9)     ppb > 0: crystal runs fast

Example: in holdover the board's PPS gains 18 ms on GNSS in 10 minutes
-> 18e-3 / 600 = 30 ppm fast -> +30000.

The UART is shared with mandeye_murata_uart_driver, so the service is stopped
while this runs and started again afterwards (needs sudo).

    murata_crystal_cal.py                  # show the stored value
    murata_crystal_cal.py 30000            # store +30000 ppb
    murata_crystal_cal.py 30000 --reset    # store, reset the STM32, show the boot line
    murata_crystal_cal.py --reset          # only reset the STM32 ($PRESET over the UART)
    murata_crystal_cal.py 0                # back to nominal
"""
import argparse
import subprocess
import sys
import time

import serial

SERVICE = "mandeye_murata_uart_driver"
MAX_PPB = 100000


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


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ppb", nargs="?", type=int, help="correction to store, parts per billion (omit to read)")
    ap.add_argument("--reset", action="store_true",
                    help="reset the STM32 ($PRESET) afterwards, so a stored value applies now")
    ap.add_argument("--port", default="/dev/ttyAMA2")
    ap.add_argument("--baud", type=int, default=921600)
    args = ap.parse_args()
    if args.ppb is not None and abs(args.ppb) > MAX_PPB:
        sys.exit("ppb out of range (max +-%d)" % MAX_PPB)

    was_running = service_active()
    if was_running:
        subprocess.run(["sudo", "systemctl", "stop", SERVICE], check=True)
    ok = False
    try:
        with serial.Serial(args.port, args.baud, timeout=0.05) as ser:
            ok = True
            if args.ppb is not None or not args.reset:
                ser.reset_input_buffer()
                ser.write(sentence("PCAL" if args.ppb is None else "PCAL,%d" % args.ppb))
                reply = read_line(ser, b"PCAL ", 2.0)
                print(reply or "no reply from the STM32")
                ok = reply is not None and "ERR" not in reply
            if ok and args.reset:
                ok = reset_stm32(ser)
            elif ok and args.ppb is not None:
                print("applies after the next STM32 reset (or run again with --reset)")
    finally:
        if was_running:
            subprocess.run(["sudo", "systemctl", "start", SERVICE], check=True)
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
