"""Record one Chapter 5 test case from the Gateway USB serial port."""

import argparse
import csv
import sys
import time
from pathlib import Path

import serial

FIELDS = (
    "gateway_rx_ms,gateway_rx_unix_ms,seq,node_ms,level,current_high,light_high,"
    "iraw_mA,irms_mA,pa0_min,pa0_max,pa1_min,pa1_max,pa1_base_mV,delta_mV,"
    "pa1_last,clip_mask,gain_permille,current_limit_mA,light_limit_mV,vref_mV,bias_mV"
).split(",")


def capture(args):
    connection = serial.Serial(baudrate=115200, timeout=0.5)
    connection.dtr = False
    connection.rts = False
    connection.port = args.port
    output = Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)

    with connection, output.open("x", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["case", *FIELDS])
        buffer = bytearray()
        collected = 0
        previous = None
        deadline = time.monotonic() + 8
        while collected < args.rows:
            buffer.extend(connection.read_until(b"\n", 512))
            if time.monotonic() >= deadline:
                raise RuntimeError(f"No valid data for 8 s after {collected} rows")
            if not buffer.endswith(b"\n"):
                if len(buffer) >= 512:
                    buffer.clear()
                continue
            line = buffer.decode("ascii", errors="replace").strip()
            buffer.clear()
            if line.startswith("#"):
                print(line, file=sys.stderr)
                continue
            values = line.split(",")
            if len(values) != len(FIELDS) or not all(value.isdecimal() for value in values):
                continue
            row = dict(zip(FIELDS, map(int, values)))
            sequence = row["seq"]
            if previous is not None and sequence != (previous + 1) & 0xFFFFFFFF:
                print(f"Sequence changed from {previous} to {sequence}", file=sys.stderr)
            previous = sequence
            writer.writerow([args.case, *values])
            stream.flush()
            collected += 1
            deadline = time.monotonic() + 8
            print(
                f"{collected}/{args.rows}  seq={sequence}  level={row['level']}  "
                f"Iraw={row['iraw_mA']} mA  Irms={row['irms_mA']} mA  "
                f"delta={row['delta_mV']} mV  clip={row['clip_mask']}"
            )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="Gateway USB port, e.g. COM5")
    parser.add_argument("--case", required=True, help="Label for this load/light combination")
    parser.add_argument("--output", required=True, help="New CSV path")
    parser.add_argument("--rows", type=int, default=20)
    args = parser.parse_args()
    if args.rows < 1:
        parser.error("--rows must be positive")
    try:
        capture(args)
    except (OSError, RuntimeError, KeyboardInterrupt) as error:
        parser.exit(1, f"Capture stopped ({error}). Any rows written remain in the CSV.\n")


if __name__ == "__main__":
    main()
