"""Tests the generated Python modules, alone and against the generated C++ headers.

Usage: test_python_codec.py GENERATED_DIR [INTEROP_PEER]
Without INTEROP_PEER the cross-language cases are skipped.
"""
import math
import random
import subprocess
import sys
import unittest

GENERATED_DIR = sys.argv[1]
PEER = sys.argv[2] if len(sys.argv) > 2 else None

sys.dont_write_bytecode = True
sys.path.insert(0, GENERATED_DIR)

import navbus  # noqa: E402
import tlink  # noqa: E402

MODULES = {"tlink": tlink, "navbus": navbus}

# Frames printed by the C++ demo program.
DEMO_HEARTBEAT = bytes.fromhex("A5 02 01 00 0E 00 40 E2 01 00 02 01 42 41 59 4B 41 52 30 31 B7 B9")
DEMO_BATTERY = bytes.fromhex("A5 02 14 00 0D 00 8C 0F 87 0F 96 0F 80 0F 2C CF FF FF 48 01 44")

# Values and order must match print_samples() in interop_peer.cpp.
SAMPLES = [
    ("tlink", tlink.Heartbeat(0xDEADBEEF, tlink.Mode.FAULT, True, b"ABC\0DEFG")),
    ("tlink", tlink.Attitude(-0.5, 0.1, -0.0, [1.5, -2.25, 1024.0])),
    ("tlink", tlink.GpsFix(0xFEDCBA9876543210, -900000000, 1800000000, -(2**31), 65535, 254, 0.1)),
    ("tlink", tlink.ImuSample([-32768, 0, 32767], [-1, 1, 2], -4000)),
    ("tlink", tlink.Command(tlink.CommandId.REBOOT, 7, [1.0, 2.0, 3.0, 4.0])),
    ("tlink", tlink.CommandAck(tlink.CommandId.CALIBRATE, tlink.CommandResult.UNSUPPORTED, 9)),
    ("tlink", tlink.BatteryStatus([4200, 4199, 4198, 4197], -2, 100)),
    ("navbus", navbus.PositionReport(0x01020304, 39.925, 32.8369, 850.5)),
    (
        "navbus",
        navbus.TrackStatus(
            77,
            navbus.TrackState.COASTING,
            [navbus.Health.DEGRADED, navbus.Health.GOOD],
            200,
            [True, False],
        ),
    ),
    ("navbus", navbus.LegacySensor([0x1234, 0xABCD], -(2**63))),
]


def build_frame(module, version, message_id, payload):
    """Frames an arbitrary payload with a valid CRC."""
    order = "little" if module is tlink else "big"
    body = bytes([version]) + message_id.to_bytes(2, order) + len(payload).to_bytes(2, order) + payload
    return bytes([module.kSync]) + body + module.frame_crc(body).to_bytes(module.kCrcSize, order)


def has_nan(message):
    values = []
    for value in vars(message).values():
        values.extend(value if isinstance(value, list) else [value])
    return any(isinstance(value, float) and math.isnan(value) for value in values)


class CodecTest(unittest.TestCase):
    def assert_status(self, status, function, *args):
        with self.assertRaises(ValueError) as caught:
            function(*args)
        self.assertEqual(caught.exception.status.name, status)

    def test_crc_reference_vectors(self):
        self.assertEqual(tlink.frame_crc(b"123456789"), 0x29B1)
        self.assertEqual(navbus.frame_crc(b"123456789"), 0xCBF43926)

    def test_matches_frames_from_the_cpp_demo(self):
        heartbeat = tlink.Heartbeat(123456, tlink.Mode.FLIGHT, True, b"BAYKAR01")
        self.assertEqual(tlink.encode_frame(heartbeat), DEMO_HEARTBEAT)
        self.assertEqual(tlink.decode_frame(DEMO_HEARTBEAT), (heartbeat, len(DEMO_HEARTBEAT)))
        battery, _ = tlink.decode_frame(DEMO_BATTERY)
        self.assertEqual(battery, tlink.BatteryStatus([3980, 3975, 3990, 3968], -12500, 72))

    def test_round_trips_every_message(self):
        self.assertEqual({type(m) for _, m in SAMPLES}, {
            *tlink.Message.__args__, *navbus.Message.__args__})
        for name, message in SAMPLES:
            module = MODULES[name]
            frame = module.encode_frame(message)
            self.assertEqual(len(frame), module.kHeaderSize + message.kWireSize + module.kCrcSize)
            decoded, consumed = module.decode_frame(memoryview(frame + b"next"))
            self.assertEqual(consumed, len(frame))
            self.assertIs(type(decoded), type(message))
            self.assertEqual(module.encode_frame(decoded), frame)

    def test_decoded_values_have_the_declared_types(self):
        track, _ = navbus.decode_frame(navbus.encode_frame(SAMPLES[8][1]))
        self.assertEqual(track, SAMPLES[8][1])
        self.assertIs(type(track.state), navbus.TrackState)
        self.assertIs(type(track.health[0]), navbus.Health)
        self.assertIs(type(track.confirmed[0]), bool)

    def test_defaults_are_encodable_and_not_shared(self):
        for name, sample in SAMPLES:
            MODULES[name].encode_frame(type(sample)())
        first = tlink.ImuSample()
        first.accel_mg[0] = 5
        self.assertEqual(tlink.ImuSample().accel_mg, [0, 0, 0])
        self.assertIs(tlink.Command().command, tlink.CommandId.SET_MODE)  # has no zero value

    def test_every_truncation_is_reported(self):
        for name, message in SAMPLES:
            module = MODULES[name]
            frame = module.encode_frame(message)
            for size in range(len(frame)):
                self.assert_status("Truncated", module.decode_frame, frame[:size])

    def test_every_bit_flip_is_rejected(self):
        for name, message in SAMPLES:
            module = MODULES[name]
            frame = module.encode_frame(message)
            for bit in range(len(frame) * 8):
                damaged = bytearray(frame)
                damaged[bit // 8] ^= 1 << (bit % 8)
                with self.assertRaises(module.ProtocolError):
                    module.decode_frame(damaged)

    def test_rejects_malformed_frames(self):
        valid = SAMPLES[0][1].encode()
        self.assert_status("BadSync", tlink.decode_frame, b"\x00")
        self.assert_status("UnsupportedVersion", tlink.decode_frame, build_frame(tlink, 0, 1, valid))
        self.assert_status("UnsupportedVersion", tlink.decode_frame, build_frame(tlink, 3, 1, valid))
        self.assert_status("UnsupportedVersion", tlink.decode_frame, build_frame(tlink, 1, 20, bytes(13)))
        self.assert_status("UnknownMessage", tlink.decode_frame, build_frame(tlink, 2, 999, valid))
        self.assert_status("BadLength", tlink.decode_frame, build_frame(tlink, 2, 1, valid + b"\0"))
        self.assert_status("BadLength", tlink.decode_frame, build_frame(tlink, 2, 1, b""))
        bad_mode = valid[:4] + b"\x07" + valid[5:]
        self.assert_status("InvalidValue", tlink.decode_frame, build_frame(tlink, 2, 1, bad_mode))
        bad_bool = valid[:5] + b"\x02" + valid[6:]
        self.assert_status("InvalidValue", tlink.decode_frame, build_frame(tlink, 2, 1, bad_bool))
        with self.assertRaises(TypeError):
            tlink.decode_frame(5)

    def test_encode_enforces_field_domains(self):
        cases = [
            tlink.Heartbeat(uptime_ms=-1),
            tlink.Heartbeat(uptime_ms=2**32),
            tlink.Heartbeat(uptime_ms=1.0),
            tlink.Heartbeat(uptime_ms=True),
            tlink.Heartbeat(mode=7),
            tlink.Heartbeat(armed=1),
            tlink.Heartbeat(callsign=b"short"),
            tlink.Heartbeat(callsign=b"too long!"),
            tlink.Heartbeat(callsign="BAYKAR01"),
            tlink.Attitude(roll_rad=1e39),
            tlink.Attitude(roll_rad="1"),
            tlink.GpsFix(timestamp_us=2**64),
            tlink.GpsFix(hdop=10**400),
            tlink.ImuSample(accel_mg=[0, 0]),
            tlink.ImuSample(accel_mg=[0, 0, 32768]),
            tlink.ImuSample(accel_mg=5),
            navbus.LegacySensor(offset=-(2**63) - 1),
        ]
        for message in cases:
            with self.subTest(message=message):
                self.assert_status("InvalidValue", message.encode)
        with self.assertRaisesRegex(tlink.ProtocolError, r"Heartbeat\.uptime_ms: value is outside"):
            cases[0].encode()

    def test_version_rules_for_encoding(self):
        self.assertEqual(tlink.encode_frame(tlink.Heartbeat(), 1)[1], 1)
        self.assert_status("UnsupportedVersion", tlink.encode_frame, tlink.BatteryStatus(), 1)
        self.assert_status("UnsupportedVersion", tlink.encode_frame, tlink.Heartbeat(), 0)
        self.assert_status("UnsupportedVersion", tlink.encode_frame, tlink.Heartbeat(), 3)
        with self.assertRaises(TypeError):
            tlink.encode_frame("Heartbeat")


@unittest.skipIf(PEER is None, "no C++ peer given")
class InteropTest(unittest.TestCase):
    def run_peer(self, mode, lines=()):
        text = "".join(line + "\n" for line in lines)
        result = subprocess.run([PEER, mode], input=text, stdout=subprocess.PIPE, universal_newlines=True, check=True)
        return result.stdout.splitlines()

    def test_both_languages_encode_the_same_values_identically(self):
        expected = [f"{name} {MODULES[name].encode_frame(message).hex()}" for name, message in SAMPLES]
        self.assertEqual(self.run_peer("samples"), expected)

    def test_both_languages_agree_on_random_and_mutated_frames(self):
        rng = random.Random(20261225)
        frames = []
        for _ in range(4000):
            name, sample = rng.choice(SAMPLES)
            module = MODULES[name]
            payload = bytearray(rng.choice([sample.encode(), rng.getrandbits(8 * sample.kWireSize).to_bytes(
                sample.kWireSize, "little")]))
            payload[rng.randrange(len(payload))] = rng.choice([0, 1, 2, 3, 255])
            if rng.random() < 0.1:
                payload = payload[:-1]
            version = rng.choice([module.kVersion] * 6 + [0, 1, 3])
            frame = bytearray(build_frame(module, version, rng.choice([sample.kId] * 9 + [999]), bytes(payload)))
            if rng.random() < 0.2:
                frame[rng.randrange(len(frame))] ^= 1 << rng.randrange(8)
            if rng.random() < 0.1:
                frame = frame[: rng.randrange(1, len(frame))]
            frames.append((name, bytes(frame)))

        verdicts = self.run_peer("echo", [f"{name} {frame.hex()}" for name, frame in frames])
        self.assertEqual(len(verdicts), len(frames))
        seen = set()
        for (name, frame), verdict in zip(frames, verdicts):
            status, consumed, again = verdict.split()
            module = MODULES[name]
            with self.subTest(frame=frame.hex()):
                try:
                    message, used = module.decode_frame(frame)
                except module.ProtocolError as error:
                    self.assertEqual(error.status.name, status)
                else:
                    self.assertEqual(("Ok", used), (status, int(consumed)))
                    if not has_nan(message):  # Python may quiet a signaling NaN
                        self.assertEqual(module.encode_frame(message, frame[1]).hex(), again)
            seen.add(status)
        self.assertEqual(seen, {"Ok"} | {status.name for status in tlink.Status})


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
