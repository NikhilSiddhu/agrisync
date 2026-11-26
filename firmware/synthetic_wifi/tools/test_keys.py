"""keys.py: TEST/FIELD markers in the header, and public PEMs from gen (field-key tripwire).
  python3 -I -B firmware/synthetic_wifi/tools/test_keys.py   (needs the cryptography package)

All keys are throwaway keys made in a temp dir. Nothing here touches ~/agrisync-keys."""
import contextlib
import importlib.util
import io
import os
import stat
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def _load(name):
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, name + ".py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


keys = _load("keys")
be = _load("build_env")


class Keys(unittest.TestCase):
    def setUp(self):
        self._t = tempfile.TemporaryDirectory()
        self.tmp = self._t.name
        self.kd = os.path.join(self.tmp, "keys")
        self.run_keys("gen", "--out", self.kd, "--settings")

    def tearDown(self):
        self._t.cleanup()

    def run_keys(self, *argv):
        with contextlib.redirect_stdout(io.StringIO()):
            return keys.main(list(argv))

    def k(self, fn):
        return os.path.join(self.kd, fn)

    def header(self, *extra, k1="release_k1.pem", k2="release_k2.pem", s="settings_pub.pem"):
        out = os.path.join(self.tmp, "keys_pub.h")
        if os.path.exists(out):
            os.remove(out)
        self.run_keys("header", "--k1", self.k(k1), "--k2", self.k(k2), "--settings-pub", self.k(s),
                      "--out", out, *extra)
        with open(out) as f:
            return f.read()

    # ---- gen
    def test_gen_writes_public_pems_644(self):
        for fn in ("release_k1.pub.pem", "release_k2.pub.pem", "settings_pub.pem"):
            st = os.stat(self.k(fn))
            self.assertEqual(stat.S_IMODE(st.st_mode), 0o644, fn)
            with open(self.k(fn)) as f:
                self.assertNotIn("PRIVATE", f.read(), fn)
        for fn in ("release_k1.pem", "release_k2.pem", "settings_priv.pem"):
            self.assertEqual(stat.S_IMODE(os.stat(self.k(fn)).st_mode), 0o600, fn)
        for priv, pub in (("release_k1.pem", "release_k1.pub.pem"), ("release_k2.pem", "release_k2.pub.pem")):
            self.assertEqual(keys.load_public_point(self.k(priv)), keys.load_public_point(self.k(pub)))
            self.assertEqual(be.pem_point(self.k(pub)), keys.load_public_point(self.k(pub)))

    def test_gen_without_settings_still_writes_release_pubs(self):
        kd = os.path.join(self.tmp, "k2")
        self.run_keys("gen", "--out", kd)
        self.assertEqual(sorted(os.listdir(kd)),
                         ["release_k1.pem", "release_k1.pub.pem", "release_k2.pem", "release_k2.pub.pem"])

    def test_gen_never_overwrites(self):
        with self.assertRaises(FileExistsError):
            self.run_keys("gen", "--out", self.kd)

    # ---- header markers
    def test_default_header_is_test(self):
        h = self.header()
        self.assertIn("\n#define AGRISYNC_KEYS_TEST 1\n", h)
        self.assertNotIn("AGRISYNC_KEYS_FIELD", h)
        self.assertLess(h.index("AGRISYNC_KEYS_TEST"), h.index("#include <stdint.h>"))

    def test_field_header(self):
        h = self.header("--field")
        self.assertIn("\n#define AGRISYNC_KEYS_FIELD 1\n", h)
        self.assertNotIn("AGRISYNC_KEYS_TEST", h)
        self.assertIn("FIELD KEYS", h)
        self.assertNotRegex(h, r"(?i)TEST KEYS|BENCH KEYS")
        pts = keys.parse_header(h)
        for name, fn in (("RELEASE_PUB_K1", "release_k1.pub.pem"), ("RELEASE_PUB_K2", "release_k2.pub.pem"),
                         ("SETTINGS_PUB", "settings_pub.pem")):
            self.assertEqual(pts[name], keys.load_public_point(self.k(fn)), name)

    def test_field_header_passes_build_env(self):
        proj = os.path.join(self.tmp, "proj")
        os.makedirs(os.path.join(proj, "src"))
        os.makedirs(os.path.join(proj, "tools"))
        with open(os.path.join(proj, "src", "keys_pub.h"), "w") as f:
            f.write(self.header("--field", k1="release_k1.pub.pem", k2="release_k2.pub.pem"))
        with open(os.path.join(ROOT, "tools", "test_key_fps.txt")) as src, \
                open(os.path.join(proj, "tools", "test_key_fps.txt"), "w") as dst:
            dst.write(src.read())
        self.assertIsNone(be.field_keys("esp32dev", {"AGRISYNC_KEYS_DIR": self.kd}, proj))
        with open(os.path.join(proj, "src", "keys_pub.h"), "w") as f:
            f.write(self.header())
        with self.assertRaisesRegex(be.BuildEnvError, "holds TEST keys"):
            be.field_keys("esp32dev", {"AGRISYNC_KEYS_DIR": self.kd}, proj)

    def test_field_refuses_shared_keys(self):
        for k1, k2, s in (("release_k1.pem", "release_k1.pub.pem", "settings_pub.pem"),
                          ("release_k1.pem", "release_k2.pem", "release_k1.pub.pem"),
                          ("release_k1.pem", "release_k2.pem", "release_k2.pub.pem")):
            with self.assertRaises(SystemExit):
                self.header("--field", k1=k1, k2=k2, s=s)
            self.assertFalse(os.path.exists(os.path.join(self.tmp, "keys_pub.h")), (k1, k2, s))

    def test_field_refuses_a_test_banner(self):
        for b in ("// TEST KEYS - bench", "// bench keys"):
            with self.assertRaises(SystemExit):
                self.header("--field", "--banner", b)

    def test_test_header_still_refuses_k1_equals_k2(self):
        with self.assertRaises(SystemExit):
            self.header(k2="release_k1.pub.pem")


class CommittedHeader(unittest.TestCase):
    def test_committed_header_is_the_test_header(self):
        with open(os.path.join(ROOT, "src", "keys_pub.h")) as f:
            h = f.read()
        self.assertIn("\n#define AGRISYNC_KEYS_TEST 1\n", h)
        self.assertNotIn("AGRISYNC_KEYS_FIELD", h)
        self.assertEqual(sorted(keys.parse_header(h)), sorted(keys.NAMES))


if __name__ == "__main__":
    unittest.main(verbosity=1)
