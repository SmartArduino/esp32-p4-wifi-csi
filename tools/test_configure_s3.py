"""Offline SC v3 checks. Run: python -m unittest discover -s tools -v"""

import json
import struct
import unittest
from unittest.mock import MagicMock, patch

if __package__:
    from . import configure_s3 as s3
else:
    import configure_s3 as s3


BASE = {"receiver_config": {"channel": 6}, "slot_enable_mask": 15,
        "capture_default_enabled": False, "usb_push_enabled": False, "sd_write_enabled": True}
TARGET = {"capture_default_enabled": True, "usb_push_enabled": True, "sd_write_enabled": False}
UPDATED = {**BASE, **TARGET}


def frame(command, sequence, data, kind=2, status=0):
    """Independent encoder following the S3 C firmware, including its bitwise CRC."""
    body = data if isinstance(data, bytes) else json.dumps(data, separators=(",", ":")).encode()
    packet = b"SC\x03" + struct.pack("<BBBHH", kind, command, status, sequence, len(body)) + body
    crc = 0xFFFF
    for byte in packet:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ (0x1021 if crc & 0x8000 else 0)) & 0xFFFF
    return packet + struct.pack("<H", crc)


class FakePort:
    def __init__(self, *replies):
        self.replies = iter(replies)
        self.writes = []
        self.rx = bytearray()

    def write(self, packet):
        self.writes.append(packet)
        self.rx.extend(next(self.replies))
        return len(packet)

    @property
    def in_waiting(self):
        return len(self.rx)

    def read(self, size):
        if not self.rx:
            raise AssertionError("Unexpected read")
        count = min(17, size)
        result = self.rx[:count]
        del self.rx[:count]
        return bytes(result)


class TestConfigureS3(unittest.TestCase):
    def setUp(self):
        output = patch("builtins.print")
        output.start()
        self.addCleanup(output.stop)

    def test_cli_requires_explicit_enable(self):
        for args, enable in (([], False), (["--enable-p4"], True)):
            serial = MagicMock()
            with patch.dict("sys.modules", {"serial": serial}), patch.object(s3, "configure") as run:
                with patch("sys.argv", ["configure_s3.py", "--port", "SIMULATED"] + args):
                    self.assertEqual(s3.main(), 0)
                port = serial.Serial.return_value.__enter__.return_value
                run.assert_called_once_with(port, enable)

    def test_default_only_reads(self):
        port = FakePort(frame(4, 1, BASE))
        s3.configure(port)
        self.assertEqual(port.writes, [bytes.fromhex("53 43 03 01 04 00 01 00 00 00 e6 c4")])

    def test_partial_system_update_save_and_readback(self):
        port = FakePort(frame(4, 1, BASE), frame(5, 2, UPDATED),
                        frame(8, 3, {"saved": True}), frame(4, 4, UPDATED))
        s3.configure(port, True)
        self.assertEqual(port.writes, [
            frame(4, 1, b"", 1), frame(5, 2, {"scope": "system", "config": TARGET}, 1),
            frame(8, 3, b"", 1), frame(4, 4, b"", 1)])

    def test_reject_sender_or_incompatible_config_before_write(self):
        for invalid in ({"sender_config": {}, "send_default_enabled": True},
                        {**BASE, "sender_config": {}}, {**BASE, "usb_push_enabled": 1}, {}):
            with self.subTest(invalid=invalid):
                port = FakePort(frame(4, 1, invalid))
                with self.assertRaisesRegex(ValueError, "S3 baseboard"):
                    s3.configure(port, True)
                self.assertEqual(len(port.writes), 1)

    def test_resync_after_noise_corruption_and_binary_events(self):
        bad = frame(4, 1, {})[:-2] + b"\x00\x00"
        oversized = b"SC\x03\x02\x04\x00\x01\x00\x01\x10"
        event = frame(0x82, 1, b"\xff\x00SC\x03", kind=3)
        port = FakePort(b"boot log here...S" + oversized + bad + event
                        + frame(4, 9, {}) + frame(3, 1, {}) + frame(4, 1, BASE))
        s3.configure(port)
        self.assertEqual(len(port.writes), 1)

    def test_wrong_status_or_missing_confirmation_stops_writes(self):
        for result in (frame(5, 2, b"", status=3), frame(5, 2, BASE)):
            port = FakePort(frame(4, 1, BASE), result)
            with self.assertRaisesRegex(RuntimeError, "BUSY|SET_CONFIG"):
                s3.configure(port, True)
            self.assertEqual(len(port.writes), 2)
        port = FakePort(frame(4, 1, BASE), frame(5, 2, UPDATED), frame(8, 3, {"saved": False}))
        with self.assertRaisesRegex(RuntimeError, "SAVE_CONFIG"):
            s3.configure(port, True)
        self.assertEqual(len(port.writes), 3)

    def test_bad_readback(self):
        port = FakePort(frame(4, 1, BASE), frame(5, 2, UPDATED),
                        frame(8, 3, {"saved": True}), frame(4, 4, BASE))
        with self.assertRaisesRegex(RuntimeError, "readback"):
            s3.configure(port, True)

    def test_timeout_without_valid_reply(self):
        port = FakePort(frame(4, 1, BASE)[:14])
        with patch.object(s3.time, "monotonic", side_effect=[0, 1, 6]):
            with self.assertRaises(TimeoutError):
                s3.configure(port, True)
        self.assertEqual(len(port.writes), 1)


if __name__ == "__main__":
    unittest.main()
