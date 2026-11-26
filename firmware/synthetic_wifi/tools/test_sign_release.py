"""sign_release.py refuses a bench image and an image whose FIRMWARE_VERSION is not --version (fix 4c).
  python3 -I -B firmware/synthetic_wifi/tools/test_sign_release.py   (needs the cryptography package)

A bench image (BENCH FAULT / BENCH IMAGE / BENCH HOST banner, or a fault name) is refused unless
--allow-bench-fault-image is given; then it signs with a loud WARNING naming what it found. The T19 R6
fault images (1.7.2 ctor_abort, 1.7.3 bad_host, -e cell_bench) are signed that way. The flag waives
nothing else: the version, secret, magic and size checks still refuse."""
import contextlib
import importlib.util
import io
import os
import tempfile
import unittest
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location("sign_release", os.path.join(HERE, "sign_release.py"))
sr = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(sr)

FLAG = "--allow-bench-fault-image"
# What main.cpp puts in each bench image (its banners and BENCH_FAULT_NAME), as C strings.
CTOR_ABORT = (b"*** BENCH FAULT ctor_abort: bench test image, never for the field ***\0"
              b"*** BENCH IMAGE cell_bench: bench test image, never for the field ***\0ctor_abort\0")
BAD_HOST = (b"*** BENCH FAULT bad_host: bench test image, never for the field ***\0"
            b"*** BENCH IMAGE cell_bench: bench test image, never for the field ***\0invalid.invalid\0")
FS_SELFTEST = b"*** BENCH IMAGE bench_fs_selftest: bench test image, never for the field ***\0"
BENCH_MARKS = (b"\0*** BENCH IMAGE cell_bench ***\0", b"\0" + FS_SELFTEST, b"\0*** BENCH HOST bench.example.org ***\0",
               b"\0*** BENCH FAULT x ***\0", b"\0bench test image\0", b"\0ctor_abort\0", b"\0setup_hang\0",
               b"\0bad_host\0", b"\0bad_chunk\0", b"[boot] BENCH FAULT setup_hang: hanging")


def image(version="1.7.1", extra=b"", n=8192):
    body = b"\0" + version.encode() + b"\0" + extra if version else extra
    return b"\xe9" + body + bytes((i * 7 + 3) & 0xFF for i in range(n - 1 - len(body)))


class Sign(unittest.TestCase):
    def setUp(self):
        self._t = tempfile.TemporaryDirectory()
        self.tmp = Path(self._t.name)
        key = ec.generate_private_key(ec.SECP256R1())
        self.key = self.tmp / "k.pem"
        self.key.write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                               serialization.NoEncryption()))
        self.env = self.tmp / "fake.env"
        self.env.write_text("DEVICE_HMAC_SECRET=fixture-secret-not-in-any-image\n")

    def tearDown(self):
        self._t.cleanup()

    def sign(self, data, version="1.7.1", extra=(), env=None):
        src = self.tmp / "firmware.bin"
        src.write_bytes(data)
        out = self.tmp / ("dist-" + version)
        err, so = io.StringIO(), io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(so):
            rc = sr.main([str(src), "--version", version, "--min", "1.7.0", "--seq", "7", "--expires-days", "14",
                          "--key", str(self.key), "--out", str(out), "--env", str(env or self.env),
                          "--now", "1795586400", *extra])
        signed = (out / ("firmware-%s.signed.bin" % version)).exists()
        self.assertEqual(signed, (out / ("manifest-%s.txt" % version)).exists())
        return rc, err.getvalue(), signed

    # ---- the field image
    def test_field_image_signs_quietly(self):
        rc, err, signed = self.sign(image())
        self.assertEqual((rc, signed), (0, True), err)
        self.assertNotIn("WARNING", err)

    # ---- bench images refused without the flag
    def test_each_bench_mark_refused(self):
        for m in BENCH_MARKS:
            rc, err, signed = self.sign(image(extra=m))
            self.assertEqual((rc, signed), (1, False), m)
            self.assertIn("bench", err.lower(), m)
            self.assertIn(FLAG, err, m)

    def test_fs_selftest_image_refused(self):
        # bench_fs_selftest carries the TEST keys: its banner (main.cpp, BENCH_IMAGE) must stop the signing.
        with open(os.path.join(os.path.dirname(HERE), "src", "main.cpp"), encoding="utf-8") as f:
            self.assertIn('"%s"' % FS_SELFTEST[:-1].decode(), f.read())
        rc, err, signed = self.sign(image("1.7.2", FS_SELFTEST), "1.7.2")
        self.assertEqual((rc, signed), (1, False), err)
        self.assertIn("BENCH IMAGE", err)

    def test_r6_images_refused_without_the_flag(self):
        for v, marks, fault in (("1.7.2", CTOR_ABORT, "ctor_abort"), ("1.7.3", BAD_HOST, "bad_host")):
            rc, err, signed = self.sign(image(v, marks), v)
            self.assertEqual((rc, signed), (1, False), v)
            self.assertIn(fault, err)

    # ---- the override
    def test_r6_images_sign_with_the_flag_and_a_warning(self):
        for v, marks, fault in (("1.7.2", CTOR_ABORT, "ctor_abort"), ("1.7.3", BAD_HOST, "bad_host")):
            rc, err, signed = self.sign(image(v, marks), v, (FLAG,))
            self.assertEqual((rc, signed), (0, True), err)
            self.assertIn("WARNING", err)
            self.assertIn(fault, err)
            self.assertIn("BENCH FAULT", err)
            self.assertNotIn("setup_hang", err)

    def test_flag_on_a_field_image_warns_nothing(self):
        rc, err, signed = self.sign(image(), extra=(FLAG,))
        self.assertEqual((rc, signed), (0, True), err)
        self.assertNotIn("WARNING", err)

    def test_flag_waives_nothing_else(self):
        bench = image("1.7.2", CTOR_ABORT)
        self.assertEqual(self.sign(bench, "1.7.3", (FLAG,))[:3:2], (1, False))          # version mismatch
        self.assertEqual(self.sign(b"\0" + bench[1:], "1.7.2", (FLAG,))[:3:2], (1, False))  # not an app image
        env = self.tmp / "leak.env"
        env.write_text("DEVICE_HMAC_SECRET=s3cr3t-hmac-VALUE-0123456789\n")
        leak = image("1.7.2", CTOR_ABORT + b"s3cr3t-hmac-VALUE-0123456789")
        self.assertEqual(self.sign(leak, "1.7.2", (FLAG,), env)[:3:2], (1, False))     # secret

    # ---- FIRMWARE_VERSION must be --version
    def test_version_must_be_embedded(self):
        for data, why in ((image("1.7.0"), "built as 1.7.0"), (image(None), "no version at all"),
                          (image("1.7.10"), "1.7.10 is not 1.7.1"), (image("11.7.1"), "11.7.1 is not 1.7.1"),
                          (image(None, b"x1.7.1x"), "not a C string")):
            rc, err, signed = self.sign(data)
            self.assertEqual((rc, signed), (1, False), why)
            self.assertIn("FIRMWARE_VERSION", err, why)

    def test_version_anywhere_as_a_c_string(self):
        for extra in (b"abc\0" + b"1.7.1\0", b"fw %s\0001.7.1\0"):
            rc, err, _ = self.sign(image(None, extra))
            self.assertEqual(rc, 0, (extra, err))


if __name__ == "__main__":
    unittest.main(verbosity=1)
