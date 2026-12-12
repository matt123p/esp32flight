#!/usr/bin/env python3
"""Set esp32flight Wi-Fi credentials over the board's USB-to-UART port."""

import argparse
import getpass
import string
import sys
import time
import warnings


def read_reply(port, expected, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = port.readline().rstrip(b"\r\n")
        if line == expected:
            return True
        if line.startswith(b"ESP32FLIGHT ERROR "):
            raise RuntimeError(line[len(b"ESP32FLIGHT ERROR "):].decode("ascii"))
    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="serial port, e.g. COM6")
    parser.add_argument("--ssid", help="network name, prompted if omitted")
    parser.add_argument("--open", action="store_true", help="network has no password")
    args = parser.parse_args()

    try:
        import serial
    except ImportError:
        parser.exit(1, "Install pyserial with python -m pip install pyserial.\n")

    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            ssid = (args.ssid if args.ssid is not None else input("Wi-Fi name (SSID): ")).encode("utf-8")
            password = "" if args.open else getpass.getpass("Wi-Fi password: ")
    except getpass.GetPassWarning:
        parser.exit(1, "Run this command in an interactive terminal to hide password entry.\n")
    except (KeyboardInterrupt, EOFError):
        parser.exit(1, "\nSetup cancelled.\n")

    encoded_password = password.encode("utf-8")
    if not 1 <= len(ssid) <= 32 or b"\0" in ssid:
        parser.error("Wi-Fi name must be 1 to 32 UTF-8 bytes.")
    if not args.open and (b"\0" in encoded_password or not (
        8 <= len(encoded_password) <= 63
        or (len(encoded_password) == 64 and all(ch in string.hexdigits for ch in password))
    )):
        parser.error("Wi-Fi password must be 8 to 63 UTF-8 bytes or a 64-digit hex key. Use --open for an open network.")

    try:
        with serial.Serial(baudrate=115200, timeout=0.25, write_timeout=2) as port:
            port.dtr = False
            port.rts = False
            port.port = args.port
            port.open()
            port.reset_input_buffer()
            for _ in range(12):
                port.write(b"\nESP32FLIGHT PING\n")
                if read_reply(port, b"ESP32FLIGHT READY", timeout=1):
                    break
            else:
                raise RuntimeError("No reply from esp32flight. Check the port and firmware version.")
            message = f"ESP32FLIGHT WIFI {ssid.hex()} {encoded_password.hex()}\n"
            port.write(message.encode("ascii"))
            if not read_reply(port, b"ESP32FLIGHT SAVED", timeout=8):
                raise RuntimeError("The board did not confirm the save.")
    except (serial.SerialException, RuntimeError) as error:
        parser.exit(1, f"{error}\n")

    print("Wi-Fi settings saved. The board is restarting.")


if __name__ == "__main__":
    main()
