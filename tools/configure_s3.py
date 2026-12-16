"""Inspect the S3 baseboard over USB CDC and optionally enable P4 streaming."""

import argparse
import binascii
import json
import struct
import sys
import time


# S3-BaseBoard/main/host_protocol_service.c: SC v3, little-endian, CRC-16/CCITT.
HEADER = struct.Struct("<3sBBBHH")
MAGIC = b"SC\x03"
GET_CONFIG, SET_CONFIG, SAVE_CONFIG = 0x04, 0x05, 0x08
STATUS = {1: "BAD_REQUEST", 2: "NOT_SUPPORTED", 3: "BUSY", 4: "INTERNAL_ERROR"}
P4_SETTINGS = {
    "capture_default_enabled": True,
    "usb_push_enabled": True,
    "sd_write_enabled": False,
}


def request(port, command, sequence, data=None):
    """Send once. Ignore unrelated replies, asynchronous events and corrupt frames."""
    payload = b"" if data is None else json.dumps(data, separators=(",", ":")).encode()
    frame = HEADER.pack(MAGIC, 1, command, 0, sequence, len(payload)) + payload
    frame += struct.pack("<H", binascii.crc_hqx(frame, 0xFFFF))
    if port.write(frame) != len(frame):
        raise OSError("Incomplete serial write")

    deadline = time.monotonic() + 5
    buf = bytearray()
    while time.monotonic() < deadline:
        buf.extend(port.read(min(port.in_waiting or 1, 4096)))
        while len(buf) >= HEADER.size:
            start = buf.find(MAGIC)
            if start < 0:
                del buf[:-2]  # Keep a possible split magic prefix.
                break
            del buf[:start]
            if len(buf) < HEADER.size:
                break
            _, kind, code, status, seq, size = HEADER.unpack_from(buf)
            if kind not in (1, 2, 3) or size > 4096:
                del buf[0]
                continue
            end = HEADER.size + size
            if len(buf) < end + 2:
                break
            if binascii.crc_hqx(buf[:end], 0xFFFF) != struct.unpack_from("<H", buf, end)[0]:
                del buf[0]
                continue
            body = buf[HEADER.size:end]
            del buf[:end + 2]
            if (kind, code, seq) != (2, command, sequence):
                continue
            if status:
                raise RuntimeError(f"Command 0x{command:02x} failed: {STATUS.get(status, status)}")
            result = json.loads(body.decode("utf-8"))
            if not isinstance(result, dict):
                raise ValueError("Expected a JSON object from the baseboard")
            return result
    raise TimeoutError(f"No valid SC v3 reply to 0x{command:02x}. Check the S3 USB CDC port.")


def s3_settings(config):
    # The C5 sender uses the same command numbers but returns sender_config.
    if ("sender_config" in config or "send_default_enabled" in config
            or not isinstance(config.get("receiver_config"), dict)
            or type(config.get("slot_enable_mask")) is not int
            or not all(isinstance(config.get(key), bool) for key in P4_SETTINGS)):
        raise ValueError("Expected the S3 baseboard configuration. Check the port and firmware.")
    return {key: config[key] for key in P4_SETTINGS}


def configure(port, enable_p4=False):
    current = s3_settings(request(port, GET_CONFIG, 1))
    print("Current S3 settings:", json.dumps(current))
    if not enable_p4:
        return

    # SET_CONFIG can already persist on this firmware. Never retry a write blindly.
    update = {"scope": "system", "config": P4_SETTINGS}
    if s3_settings(request(port, SET_CONFIG, 2, update)) != P4_SETTINGS:
        raise RuntimeError("SET_CONFIG did not return the requested settings")
    if request(port, SAVE_CONFIG, 3).get("saved") is not True:
        raise RuntimeError("SAVE_CONFIG did not confirm the NVS write")
    verified = s3_settings(request(port, GET_CONFIG, 4))
    if verified != P4_SETTINGS:
        raise RuntimeError("GET_CONFIG readback differs from the requested settings")
    print("Save confirmed. Current S3 settings:", json.dumps(verified))
    print("Connect the S3 to the P4 USB host and reset the S3 to start capture.")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--port", required=True, help="S3 USB CDC port, e.g. COM7 or /dev/ttyACM0")
    parser.add_argument("--enable-p4", action="store_true",
                        help="Save capture on boot, USB push on and SD writes off. Default: read only.")
    args = parser.parse_args()
    try:
        import serial
    except ImportError:
        parser.error("Install pyserial with: python -m pip install pyserial")
    try:
        with serial.Serial(args.port, 115200, timeout=0.1, write_timeout=2) as port:
            port.reset_input_buffer()
            configure(port, args.enable_p4)
    except (OSError, RuntimeError, ValueError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        if args.enable_p4:
            print("Check current settings without --enable-p4 before retrying.", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
