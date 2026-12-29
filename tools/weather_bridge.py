#!/usr/bin/env python3
"""Replay Garmin weather FIT payloads from a Mac through the Cardputer USB port.

Requires pyserial. Capture produces editable hex payloads from the bridge's
current forecast. Send transmits them to one named watch and checks the watch's
transport and applied status after each message.
"""

import argparse
import pathlib
import re
import sys
import time

import serial


class BridgeError(Exception):
    pass


class Bridge:
    def __init__(self, port):
        self.serial = serial.Serial(port, 115200, timeout=0.25)

    def close(self):
        self.serial.close()

    def command(self, value):
        self.serial.write((value + "\n").encode("ascii"))
        self.serial.flush()

    def until(self, predicate, timeout=12):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            line = self.serial.readline().decode("utf-8", "replace").strip()
            if line.startswith("WXHOST "):
                print(line, flush=True)
                if predicate(line):
                    return line
                if any(error in line for error in ("invalid", "not ready", "wrong watch")):
                    raise BridgeError(line)
        raise BridgeError("Timed out waiting for Cardputer response")

    def capture(self, output):
        self.command("wxdump")
        payloads = {}
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline and len(payloads) < 2:
            line = self.serial.readline().decode("utf-8", "replace").strip()
            if line == "WXHOST no forecast":
                raise BridgeError("The Cardputer has no current forecast")
            match = re.fullmatch(r"WXHOST (definition|data) ([0-9a-f]+)", line)
            if match:
                payloads[match.group(1)] = match.group(2)
        if len(payloads) != 2:
            raise BridgeError("Timed out waiting for weather payloads")
        output.mkdir(parents=True, exist_ok=True)
        for name, value in payloads.items():
            path = output / (name + ".hex")
            path.write_text(value + "\n", encoding="ascii")
            print(f"Saved {len(value) // 2} bytes to {path}")

    def wait_for_watch(self, watch):
        self.command(f"wxhost on {watch}")
        self.until(lambda line: line == f"WXHOST enabled target={watch}")
        self.command(f"sync {watch}")
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            self.command("wxstatus")
            line = self.until(lambda value: value.startswith("WXHOST status "), 4)
            if f"ready=1 active={watch} target={watch} enabled=1" in line:
                return
            time.sleep(1)
        raise BridgeError(f"Watch {watch} did not become ready within 90 seconds")

    def send_payload(self, kind, payload):
        self.command(f"wxbegin {kind}")
        self.until(lambda line: line == f"WXHOST begin step={kind}")
        for start in range(0, len(payload), 100):
            self.command("wxadd " + payload[start:start + 100].hex())
            self.until(lambda line: line.startswith("WXHOST buffered="))
        self.command("wxsend")
        self.until(lambda line: line.startswith(f"WXHOST sent step={kind} "))
        line = self.until(lambda value: value.startswith(f"WXHOST response step={kind} "), 20)
        match = re.fullmatch(r"WXHOST response step=\d+ status=(\d+) applied=(-?\d+)", line)
        if not match or match.group(1) != "0" or (kind in (5011, 5012) and match.group(2) != "0"):
            raise BridgeError(f"Watch rejected step {kind}: {line}")


def read_hex(path):
    value = "".join(path.read_text(encoding="ascii").split())
    if not value or len(value) % 2 or not re.fullmatch(r"[0-9a-fA-F]+", value):
        raise BridgeError(f"Invalid hex payload in {path}")
    payload = bytes.fromhex(value)
    if len(payload) > 594:
        raise BridgeError(f"Payload in {path} exceeds the 594 byte GFDI limit")
    return payload


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="/dev/cu.usbmodem11101")
    actions = parser.add_subparsers(dest="action", required=True)
    capture = actions.add_parser("capture", help="save the current forecast FIT payloads as hex")
    capture.add_argument("--output", type=pathlib.Path, default=pathlib.Path("weather-test"))
    send = actions.add_parser("send", help="send editable FIT payloads to one watch")
    send.add_argument("--watch", type=int, choices=(1, 2), required=True)
    send.add_argument("--input", type=pathlib.Path, default=pathlib.Path("weather-test"))
    actions.add_parser("release", help="resume automatic Cardputer weather transfers")
    args = parser.parse_args()

    bridge = Bridge(args.port)
    try:
        if args.action == "capture":
            bridge.capture(args.output)
        elif args.action == "send":
            definition = read_hex(args.input / "definition.hex")
            data = read_hex(args.input / "data.hex")
            bridge.wait_for_watch(args.watch)
            bridge.send_payload(5026, bytes((1, 7, 1, 1)))
            bridge.send_payload(5011, definition)
            bridge.send_payload(5012, data)
            print("Watch applied all weather steps. Check the Weather glance.")
        else:
            bridge.command("wxhost off")
            bridge.until(lambda line: line == "WXHOST disabled")
    finally:
        bridge.close()


if __name__ == "__main__":
    try:
        main()
    except (BridgeError, serial.SerialException, OSError) as exc:
        print(f"weather bridge: {exc}", file=sys.stderr)
        sys.exit(1)
