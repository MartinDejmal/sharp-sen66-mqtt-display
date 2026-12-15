"""Provision the SEN66 CHECK_ONLY client over the ESP32-C3 USB Serial/JTAG port."""

import argparse
import getpass
import hashlib
from pathlib import Path
import re
import sys
import time
import warnings


def artifact(path):
    image = path.read_bytes()
    if len(image) < 80 or image[0] != 0xE9 or image[12:14] != b"\x05\x00":
        raise ValueError("Expected an ESP32-C3 application firmware.bin")
    if image[32:36] != b"\x32\x54\xcd\xab":
        raise ValueError("Missing ESP application descriptor")
    version = image[48:80].split(b"\0", 1)[0].decode("utf-8")
    return hashlib.sha256(image).hexdigest(), len(image), version


def secret(from_stdin):
    if from_stdin:
        if sys.stdin.isatty():
            raise ValueError("Use the hidden prompt or pipe --stdin from a secret provider")
        value = sys.stdin.readline(259).rstrip("\r\n")
    else:
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            value = getpass.getpass("OTA device token: ")
    if not re.fullmatch(r"[a-zA-Z0-9._~+/=\-]{1,256}", value):
        raise ValueError("Invalid OTA token format")
    return value


def exchange(port, command, expected):
    port.write(command + b"\n")
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        reply = port.read_until(size=512).strip()
        if reply.startswith(expected):
            return reply
        if reply == b"OTA SERVICE FAILED":
            raise ValueError("Device could not verify the artifact or save the settings")
    raise ValueError("No matching USB response. Check the port, firmware and service window.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="Native USB Serial/JTAG, e.g. COM8 or /dev/ttyACM0")
    commands = parser.add_subparsers(dest="action", required=True)
    for name in ("artifact", "set", "bind", "clear", "status"):
        command = commands.add_parser(name)
        if name in ("artifact", "set", "bind"):
            command.add_argument("firmware", type=Path)
        if name == "set":
            command.add_argument("--stdin", action="store_true", help="Read token from a pipe")
    args = parser.parse_args()
    digest = size = None
    if hasattr(args, "firmware"):
        digest, size, version = artifact(args.firmware)
        if args.action == "artifact":
            print(f"SHA-256 {digest}\nSize    {size} B\nVersion {version}")
            return
    if not args.port:
        parser.error("--port is required for USB commands")

    try:
        import serial
    except ImportError as error:
        raise ValueError("Install pyserial with python -m pip install pyserial") from error

    if args.action == "set":
        command = f"ota set {digest} {size} {secret(args.stdin)}".encode("ascii")
    elif args.action == "bind":
        command = f"ota bind {digest} {size}".encode("ascii")
    else:
        command = f"ota {args.action}".encode("ascii")

    with serial.Serial(baudrate=115200, timeout=0.25, write_timeout=2) as port:
        port.dtr = port.rts = False
        port.port = args.port
        port.open()
        port.reset_input_buffer()
        if args.action != "status":
            exchange(port, b"ota service", b"OTA SERVICE READY")
            exchange(port, command, b"OTA SERVICE OK")
            print("OTA service settings verified")
        print(exchange(port, b"ota status", b"OTA CHECK_ONLY: ").decode("ascii"))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, UnicodeError, getpass.GetPassWarning) as error:
        sys.exit(f"OTA USB: {error}")
