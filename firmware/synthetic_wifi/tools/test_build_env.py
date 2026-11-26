"""Unit tests for tools/build_env.py (the PlatformIO pre-script).
  python3 -I firmware/synthetic_wifi/tools/test_build_env.py
-I keeps the script's directory off sys.path, so build_env is loaded from its explicit path."""
import base64
import hashlib
import importlib.util
import os
import re
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location("build_env", os.path.join(HERE, "build_env.py"))
be = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(be)


def q(v):
    return '"%s"' % v


FIELD = ("esp32dev",)
NO_KNOBS = FIELD + ("bench_fs_selftest",)   # take neither BENCH_FAULT nor BENCH_CELL_HOST
ROOT = os.path.dirname(HERE)
PROTOCOL_DIR = os.environ.get("PROTOCOL_DIR", "/Users/nikhilsiddhu/Project/worktrees/rootstock-2/protocol/1.7")
SPKI = bytes.fromhex("3059301306072a8648ce3d020106082a8648ce3d030107034200")
KEY_FILES = (("RELEASE_PUB_K1", "release_k1.pub.pem"), ("RELEASE_PUB_K2", "release_k2.pub.pem"),
             ("SETTINGS_PUB", "settings_pub.pem"))


def point(seed):
    """A throwaway 65-byte uncompressed point (build_env checks bytes, not the curve)."""
    return b"\x04" + hashlib.sha256(b"x" + seed.encode()).digest() + hashlib.sha256(b"y" + seed.encode()).digest()


def pub_pem(p):
    b = base64.b64encode(SPKI + p).decode()
    return "-----BEGIN PUBLIC KEY-----\n%s\n%s\n-----END PUBLIC KEY-----\n" % (b[:64], b[64:])


def header(points, marker="AGRISYNC_KEYS_FIELD"):
    out = ["#pragma once", "// FIELD KEYS", "#define %s 1" % marker if marker else "", "#include <stdint.h>"]
    for name, _ in KEY_FILES:
        out.append("inline constexpr uint8_t %s[65] = {" % name)
        out.append("    " + ", ".join("0x%02x" % b for b in points[name]) + ",")
        out.append("};")
    return "\n".join(out) + "\n"


class FieldProject:
    """A temp project (src/keys_pub.h, tools/test_key_fps.txt) and a keys dir of public PEMs."""
    def __init__(self, points=None, pems=None, marker="AGRISYNC_KEYS_FIELD", deny=(), header_text=None):
        self._t = tempfile.TemporaryDirectory()
        self.dir = self._t.name
        self.points = points or {n: point(n) for n, _ in KEY_FILES}
        os.makedirs(os.path.join(self.dir, "src"))
        os.makedirs(os.path.join(self.dir, "tools"))
        os.makedirs(os.path.join(self.dir, "keys"))
        with open(os.path.join(self.dir, "src", "keys_pub.h"), "w") as f:
            f.write(header_text if header_text is not None else header(self.points, marker))
        with open(os.path.join(self.dir, "tools", "test_key_fps.txt"), "w") as f:
            f.write("# denylist\n" + "".join("%s  test\n" % be.key_fp(p) for p in deny))
        pems = pems if pems is not None else self.points
        for name, fn in KEY_FILES:
            if pems.get(name) is not None:
                with open(os.path.join(self.dir, "keys", fn), "w") as f:
                    f.write(pub_pem(pems[name]))
        self.environ = {"AGRISYNC_KEYS_DIR": os.path.join(self.dir, "keys"), "CELL_APN": "jionet"}

    def check(self, pioenv="esp32dev", environ=None):
        return be.field_keys(pioenv, self.environ if environ is None else environ, self.dir)

    def close(self):
        self._t.cleanup()
HOST_DEF = ("CELL_HOST", '"ingest.agrisync.tech"')


def ini_transports():
    """{env: TRANSPORT} from platformio.ini, following extends."""
    import configparser
    cp = configparser.ConfigParser(interpolation=None, inline_comment_prefixes=(";",))
    cp.read(os.path.join(ROOT, "platformio.ini"))

    def tr(sec):
        m = re.search(r"-DTRANSPORT=(\d+)", cp.get(sec, "build_flags", fallback=""))
        if m:
            return m.group(1)
        ext = cp.get(sec, "extends", fallback="").strip()
        return tr(ext if ext.startswith("env:") or ext == "common" else "env:" + ext) if ext else None
    return {s[4:]: tr(s) for s in cp.sections() if s.startswith("env:")}


class FakeEnv:
    def __init__(self, pioenv="esp32dev", project_dir=ROOT, src_dir=None):
        self.cppdefines = []
        self.exit_code = None
        self.pioenv = pioenv
        self.project_dir = project_dir
        self.src_dir = src_dir or os.path.join(project_dir, "src")

    def subst(self, s):
        return {"$PROJECT_SRC_DIR": self.src_dir}[s]

    def __getitem__(self, k):
        return {"PIOENV": self.pioenv, "PROJECT_DIR": self.project_dir}[k]

    def StringifyMacro(self, v):
        return q(v)

    def Append(self, CPPDEFINES):
        self.cppdefines.extend(CPPDEFINES)

    def Exit(self, code):
        self.exit_code = code


class Resolve(unittest.TestCase):
    def test_defaults(self):
        self.assertEqual(be.resolve({}, "esp32dev"), {"version": "1.7.0", "fault": "none", "device": "esp32-smoke-01",
                                                      "host": None, "image": False})

    def test_empty_values_take_defaults(self):
        for e in NO_KNOBS + ("bench_wifi", "cell_bench"):
            self.assertEqual(be.resolve({"FW_VERSION": "", "BENCH_FAULT": "", "DEVICE_ID": "", "BENCH_CELL_HOST": ""}, e),
                             be.resolve({}, e))

    def test_good_versions(self):
        for v in ("1.7.0", "1.7.1", "1.7.6", "1.7.42", "1.7.999"):
            self.assertEqual(be.resolve({"FW_VERSION": v}, "esp32dev")["version"], v)

    def test_bad_versions(self):
        for v in ("1.7", "1.7.", "1.7.1000", "1.8.0", "2.7.1", "1.7.1a", " 1.7.1", "1.7.1\n", "1x7.1",
                  "v1.7.1", "1.7.-1", "1.7.1.0", '1.7.1"', "1.7.1;rm"):
            with self.assertRaises(be.BuildEnvError, msg=v) as cm:
                be.resolve({"FW_VERSION": v}, "esp32dev")
            self.assertIn("FW_VERSION", str(cm.exception))

    def test_faults_in_bench_envs(self):
        for e in ("bench_wifi", "cell_bench"):
            for f in be.FAULTS:
                self.assertEqual(be.resolve({"BENCH_FAULT": f}, e)["fault"], f)
        self.assertEqual(be.FAULTS, ("none", "ctor_abort", "setup_hang", "bad_host", "bad_chunk"))

    def test_bad_faults(self):
        for e in ("bench_wifi", "cell_bench"):
            for f in ("NONE", "Ctor_abort", "ctor-abort", "abort", "bad_host ", "1", "bad_chunk,bad_host"):
                with self.assertRaises(be.BuildEnvError, msg=f) as cm:
                    be.resolve({"BENCH_FAULT": f}, e)
                self.assertIn("BENCH_FAULT", str(cm.exception))

    def test_field_envs_refuse_any_fault(self):
        # esp32dev, bench_fs_selftest, an unknown env and no env at all: a field build.
        for e in NO_KNOBS + ("some_new_env", "", None):
            for f in be.FAULTS[1:] + ("boom", "NONE"):
                with self.assertRaises(be.BuildEnvError, msg=(e, f)) as cm:
                    be.resolve({"BENCH_FAULT": f}, e)
                self.assertIn("BENCH_FAULT", str(cm.exception))
                self.assertIn("field", str(cm.exception))
            for f in ("", "none"):
                self.assertEqual(be.resolve({"BENCH_FAULT": f}, e)["fault"], "none")

    def test_field_and_wifi_envs_refuse_a_host(self):
        for e in NO_KNOBS + ("bench_wifi", "some_new_env", None):
            for h in ("bench.example.org", "ingest.agrisync.tech", "Bad:1"):
                with self.assertRaises(be.BuildEnvError, msg=(e, h)) as cm:
                    be.resolve({"BENCH_CELL_HOST": h}, e)
                self.assertIn("BENCH_CELL_HOST", str(cm.exception))

    def test_bench_image_envs(self):
        # bench_fs_selftest is the field build plus a boot self-test: without BENCH_IMAGE it would be a
        # TEST-keyed image with no bench mark, which sign_release.py would sign (round 4 fix 1).
        for e in ("cell_bench", "bench_fs_selftest"):
            self.assertTrue(be.resolve({}, e)["image"], e)
        for e in FIELD + ("bench_wifi", "some_new_env", None):
            self.assertFalse(be.resolve({}, e)["image"], e)
        self.assertEqual(be.defines(be.resolve({}, "bench_fs_selftest"), q),
                         [("FIRMWARE_VERSION", '"1.7.0"'), ("DEVICE_ID", '"esp32-smoke-01"'), HOST_DEF,
                          ("BENCH_IMAGE", 1)])

    def test_host_regex(self):
        for h in ("bench.example.org", "a.b", "pi-1.lan.example.org", "x" * 30 + "." + "y" * 32, "10.0.0.5"):
            self.assertEqual(be.resolve({"BENCH_CELL_HOST": h}, "cell_bench")["host"], h, h)
        for h in ("Bench.example.org", "BENCH.EXAMPLE.ORG", "bench.example.org:8443", "bench.example.org:80",
                  "https://bench.example.org", "http://bench.example.org", "bench.example.org.",
                  "x" * 31 + "." + "y" * 32, "localhost", "bench", "-bench.example.org", "bench-.example.org",
                  "bench.-example.org", "bench..example.org", ".bench.example.org", "bench.example.org/x",
                  "bench_1.example.org", " bench.example.org", "bench.example.org\n", 'b".example.org',
                  "bench.exa mple.org", "b\u00f8x.example.org"):
            with self.assertRaises(be.BuildEnvError, msg=h) as cm:
                be.resolve({"BENCH_CELL_HOST": h}, "cell_bench")
            self.assertIn("BENCH_CELL_HOST", str(cm.exception))
        self.assertEqual(len("x" * 30 + "." + "y" * 32), 63)

    def test_host_with_bad_host_fault_refused(self):
        with self.assertRaises(be.BuildEnvError) as cm:
            be.resolve({"BENCH_CELL_HOST": "bench.example.org", "BENCH_FAULT": "bad_host"}, "cell_bench")
        self.assertIn("bad_host", str(cm.exception))

    def test_build_flags_naming_a_bench_macro_refused(self):
        for e in NO_KNOBS + ("bench_wifi", "cell_bench", None):
            for k in ("PLATFORMIO_BUILD_FLAGS", "PLATFORMIO_BUILD_SRC_FLAGS", "PLATFORMIO_SRC_BUILD_FLAGS"):
                for v in ("-DBENCH_FAULT_SETUP_HANG", "-D BENCH_FAULT_BAD_HOST=1", "-DX -DBENCH_IMAGE",
                          "-DBENCH_CELL_HOST=\\\"a.b\\\"", "-DBENCH_FAULT"):
                    with self.assertRaises(be.BuildEnvError, msg=(e, k, v)) as cm:
                        be.resolve({k: v}, e)
                    self.assertIn(k, str(cm.exception))
            self.assertEqual(be.resolve({"PLATFORMIO_BUILD_FLAGS": "-DMODEM_TRACE=1"}, e)["fault"], "none")

    def test_device_ids(self):
        for d in ("esp32-smoke-01", "A", "box-07", "x" * 32):
            self.assertEqual(be.resolve({"DEVICE_ID": d}, "esp32dev")["device"], d)
        for d in ("x" * 33, "box_07", "box 07", 'b"x', "box.07", "b\\x", "b\u00f8x"):
            with self.assertRaises(be.BuildEnvError, msg=d) as cm:
                be.resolve({"DEVICE_ID": d}, "esp32dev")
            self.assertIn("DEVICE_ID", str(cm.exception))


class Defines(unittest.TestCase):
    def test_field_default(self):
        d = be.defines(be.resolve({}, "esp32dev"), q)
        self.assertEqual(d, [("FIRMWARE_VERSION", '"1.7.0"'), ("DEVICE_ID", '"esp32-smoke-01"'), HOST_DEF])
        self.assertFalse(any(name.startswith("BENCH") for name, _ in d))

    def test_field_identical_unset_none_empty(self):
        for e in FIELD:
            want = be.defines(be.resolve({}, e), q)
            for v in ("", "none"):
                for environ in ({"BENCH_FAULT": v}, {"BENCH_CELL_HOST": v}, {"BENCH_FAULT": v, "BENCH_CELL_HOST": v}):
                    self.assertEqual(be.defines(be.resolve(environ, e), q), want, (e, environ))
            keys = FieldProject()                   # a good field key setup, for esp32dev
            self.addCleanup(keys.close)
            env = FakeEnv(e, keys.dir)
            be.apply(env, dict(keys.environ, BENCH_FAULT="none", BENCH_CELL_HOST=""))
            self.assertIsNone(env.exit_code)
            self.assertEqual(env.cppdefines, want)

    def test_each_fault_defines_exactly_its_macro(self):
        for e in ("bench_wifi", "cell_bench"):
            for f in be.FAULTS[1:]:
                d = be.defines(be.resolve({"BENCH_FAULT": f, "FW_VERSION": "1.7.2"}, e), q)
                self.assertEqual([n for n, _ in d if n.startswith("BENCH_FAULT")], ["BENCH_FAULT_" + f.upper()])
                self.assertIn(("FIRMWARE_VERSION", '"1.7.2"'), d)

    def test_cell_bench(self):
        self.assertEqual(be.defines(be.resolve({}, "cell_bench"), q),
                         [("FIRMWARE_VERSION", '"1.7.0"'), ("DEVICE_ID", '"esp32-smoke-01"'), HOST_DEF,
                          ("BENCH_IMAGE", 1)])
        d = be.defines(be.resolve({"BENCH_CELL_HOST": "bench.example.org", "BENCH_FAULT": "bad_chunk"}, "cell_bench"), q)
        self.assertEqual(d, [("FIRMWARE_VERSION", '"1.7.0"'), ("DEVICE_ID", '"esp32-smoke-01"'),
                             ("CELL_HOST", '"bench.example.org"'), ("BENCH_IMAGE", 1),
                             ("BENCH_CELL_HOST", '"bench.example.org"'), ("BENCH_FAULT_BAD_CHUNK", 1)])
        self.assertEqual([n for n, _ in d].count("CELL_HOST"), 1)


class FlagEnv(unittest.TestCase):
    """PROV_SEQ0 and CELL_APN reach the compiler line through platformio.ini's ${sysenv.*}: a value with
    a space or a quote would add flags of its own (a bench fault in a field image)."""
    INJECT = ("5 -DBENCH_FAULT_SETUP_HANG", "5\t-DBENCH_IMAGE", "5'-DX'", '5"', "-DBENCH_FAULT_BAD_HOST",
              "0x5", "+5", "5 ", " 5", "5\n", "0", "00", "4294967296", "1e3", "٥")

    def test_prov_seq0_digits_only(self):
        for v in ("1", "5", "123456", "4294967295"):
            self.assertEqual(be.resolve({"PROV_SEQ0": v}, "esp32dev")["version"], "1.7.0", v)
        for e in NO_KNOBS + ("bench_wifi", "cell_bench"):
            for v in self.INJECT:
                with self.assertRaisesRegex(be.BuildEnvError, "PROV_SEQ0", msg=(e, v)):
                    be.resolve({"PROV_SEQ0": v}, e)

    def test_cell_apn_plain(self):
        for v in ("jionet", "airtelgprs.com", "x", "a-b_c.d"):
            self.assertEqual(be.resolve({"CELL_APN": v}, "esp32dev")["fault"], "none", v)
        for e in NO_KNOBS + ("bench_wifi", "cell_bench"):
            for v in ("jionet -DBENCH_FAULT_SETUP_HANG", 'x" -DBENCH_IMAGE "', "x'", "a b", "a\\b", "x" * 64,
                      "jio$net", "jionet\n"):
                with self.assertRaisesRegex(be.BuildEnvError, "CELL_APN", msg=(e, v)):
                    be.resolve({"CELL_APN": v}, e)

    def test_field_build_needs_an_apn(self):
        # round 4 fix 3: an unset or empty CELL_APN built a field image that registers with APN "".
        p = FieldProject()
        self.addCleanup(p.close)
        for e in FIELD + ("some_new_env", None):
            for apn in (None, ""):
                environ = dict(p.environ)
                environ.pop("CELL_APN")
                if apn is not None:
                    environ["CELL_APN"] = apn
                with self.assertRaisesRegex(be.BuildEnvError, "CELL_APN", msg=(e, apn)):
                    be.field_apn(e, environ)
                env = FakeEnv(e or "esp32dev", p.dir)
                self.assertIsNone(be.apply(env, environ), (e, apn))
                self.assertEqual((env.exit_code, env.cppdefines), (1, []), (e, apn))
            for bad in ("jio net", "x" * 64):
                with self.assertRaisesRegex(be.BuildEnvError, "CELL_APN", msg=(e, bad)):
                    be.field_apn(e, {"CELL_APN": bad})
            self.assertIsNone(be.field_apn(e, {"CELL_APN": "jionet"}), e)
        env = FakeEnv("esp32dev", p.dir)
        self.assertIsNotNone(be.apply(env, p.environ))
        self.assertIsNone(env.exit_code)
        for e in be.TEST_KEY_ENVS:                       # bench images: the operator's own SIM, own export
            self.assertIsNone(be.field_apn(e, {}), e)

    def test_unset_left_to_main_cpp(self):
        # Unset or empty PROV_SEQ0 is refused by main.cpp (#ifndef / static_assert >= 1), not here.
        self.assertEqual(be.resolve({}, "esp32dev"), be.resolve({"PROV_SEQ0": "7", "CELL_APN": "jionet"}, "esp32dev"))


class Banner(unittest.TestCase):
    """Fix 6b: a silently defaulted version or device id is visible in the build log."""
    def test_defaults_marked(self):
        b = be.banner(be.resolve({}, "esp32dev"), "esp32dev", {})
        self.assertIn("FIRMWARE_VERSION=1.7.0 (default: FW_VERSION unset)", b)
        self.assertIn("DEVICE_ID=esp32-smoke-01 (default: DEVICE_ID unset)", b)

    def test_given_values_unmarked(self):
        environ = {"FW_VERSION": "1.7.1", "DEVICE_ID": "esp32-smoke-01"}
        b = be.banner(be.resolve(environ, "esp32dev"), "esp32dev", environ)
        self.assertIn("FIRMWARE_VERSION=1.7.1 DEVICE_ID=esp32-smoke-01", b)
        self.assertNotIn("default", b)
        self.assertNotIn("BENCH", b)

    def test_empty_counts_as_default(self):
        environ = {"FW_VERSION": "", "DEVICE_ID": ""}
        b = be.banner(be.resolve(environ, "esp32dev"), "esp32dev", environ)
        self.assertEqual(b.count("(default:"), 2)

    def test_bench_marks(self):
        environ = {"FW_VERSION": "1.7.2", "BENCH_FAULT": "ctor_abort"}
        b = be.banner(be.resolve(environ, "cell_bench"), "cell_bench", environ)
        self.assertIn("BENCH IMAGE", b)
        self.assertIn("BENCH FAULT ctor_abort", b)

    def test_apply_prints_it(self):
        import contextlib
        import io
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            be.apply(FakeEnv("bench_fs_selftest"), {"DEVICE_ID": "box-1"})
        self.assertIn("FIRMWARE_VERSION=1.7.0 (default: FW_VERSION unset) DEVICE_ID=box-1", out.getvalue())


class FieldKeys(unittest.TestCase):
    """A field image must carry the field release and settings keys (INSTALL.md 19.3-19.5): FIELD marker,
    no TEST marker, no denylisted (TEST or bench) point, and the points of AGRISYNC_KEYS_DIR's public PEMs."""
    def proj(self, **kw):
        p = FieldProject(**kw)
        self.addCleanup(p.close)
        return p

    def refused(self, p, pattern, pioenv="esp32dev", environ=None):
        with self.assertRaisesRegex(be.BuildEnvError, pattern) as cm:
            p.check(pioenv, environ)
        self.assertIn("INSTALL.md 19.3-19.5", str(cm.exception))

    def test_good_field_header_passes(self):
        p = self.proj(deny=(point("other"),))
        for e in ("esp32dev", "some_new_env"):
            self.assertIsNone(p.check(e), e)

    def test_test_marker_refused(self):
        self.refused(self.proj(marker="AGRISYNC_KEYS_TEST"), "holds TEST keys")
        both = self.proj()
        with open(os.path.join(both.dir, "src", "keys_pub.h"), "a") as f:
            f.write("#define AGRISYNC_KEYS_TEST 1\n")
        self.refused(both, "holds TEST keys")
        self.refused(self.proj(marker=None), "AGRISYNC_KEYS_FIELD")
        self.refused(self.proj(marker="AGRISYNC_KEYS_FIELDX"), "AGRISYNC_KEYS_FIELD")

    def test_denylisted_point_refused(self):
        for name, _ in KEY_FILES:
            p = self.proj()
            with open(os.path.join(p.dir, "tools", "test_key_fps.txt"), "a") as f:
                f.write(be.key_fp(p.points[name]) + "  rootstock TEST\n")
            self.refused(p, name)

    def test_missing_denylist_refused(self):
        p = self.proj()
        os.remove(os.path.join(p.dir, "tools", "test_key_fps.txt"))
        self.refused(p, "test_key_fps.txt")

    def test_keys_dir_missing_refused(self):
        p = self.proj()
        self.refused(p, "AGRISYNC_KEYS_DIR", environ={})
        self.refused(p, "AGRISYNC_KEYS_DIR", environ={"AGRISYNC_KEYS_DIR": ""})
        self.refused(p, "AGRISYNC_KEYS_DIR", environ={"AGRISYNC_KEYS_DIR": os.path.join(p.dir, "nope")})

    def test_header_not_matching_keys_dir_refused(self):
        for name, fn in KEY_FILES:
            pems = {n: point(n) for n, _ in KEY_FILES}
            pems[name] = point("someone else")
            self.refused(self.proj(pems=pems), name)
            pems[name] = None                                    # the .pub.pem is missing
            self.refused(self.proj(pems=pems), fn)

    def test_private_or_bad_pem_refused(self):
        p = self.proj()
        with open(os.path.join(p.dir, "keys", "release_k1.pub.pem"), "w") as f:
            f.write("-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n")
        self.refused(p, "release_k1.pub.pem")
        for der, why in ((SPKI[:-1] + b"\x01" + p.points["RELEASE_PUB_K1"], "not a BIT STRING of 66"),
                         (SPKI.replace(bytes.fromhex("030107"), bytes.fromhex("030108")) + p.points["RELEASE_PUB_K1"],
                          "another curve OID"),
                         (SPKI + p.points["RELEASE_PUB_K1"] + b"\0", "trailing byte")):
            b = base64.b64encode(der).decode()
            with open(os.path.join(p.dir, "keys", "release_k1.pub.pem"), "w") as f:
                f.write("-----BEGIN PUBLIC KEY-----\n%s\n-----END PUBLIC KEY-----\n" % b)
            with self.subTest(why):
                self.refused(p, "release_k1.pub.pem is not a P-256 public key")

    def test_same_key_twice_refused(self):
        pts = {n: point(n) for n, _ in KEY_FILES}
        for a, b in (("RELEASE_PUB_K1", "RELEASE_PUB_K2"), ("RELEASE_PUB_K1", "SETTINGS_PUB"),
                     ("RELEASE_PUB_K2", "SETTINGS_PUB")):
            q = dict(pts)
            q[b] = q[a]
            self.refused(self.proj(points=q), "same key")

    def test_missing_array_refused(self):
        p = self.proj(header_text="#define AGRISYNC_KEYS_FIELD 1\n")
        self.refused(p, "RELEASE_PUB_K1")

    def test_every_cellular_test_key_env_is_a_bench_image(self):
        # A TRANSPORT=2 env exempt from the field keys must define BENCH_IMAGE (banner, sign_release refuses
        # it, main.cpp #error backstop); bench_wifi is TRANSPORT=1, which no field box runs.
        tr = ini_transports()
        self.assertEqual(tr["esp32dev"], "2")
        self.assertEqual(tr["bench_wifi"], "1")
        for e in be.TEST_KEY_ENVS:
            self.assertIn(e, tr, e)
            if tr[e] != "1":
                self.assertIn(e, be.IMAGE_ENVS, e)
        for e, t in tr.items():
            if e not in be.TEST_KEY_ENVS:
                self.assertEqual(t, "2", e)

    def test_checks_the_src_dir_the_build_compiles(self):
        # round 4 fix 4: PLATFORMIO_SRC_DIR / src_dir moves the sources; the check must read that keys_pub.h.
        p = self.proj()
        other = os.path.join(p.dir, "other_src")
        os.makedirs(other)
        with open(os.path.join(other, "keys_pub.h"), "w") as f:
            f.write(header(p.points, "AGRISYNC_KEYS_TEST"))
        self.assertIsNone(be.field_keys("esp32dev", p.environ, p.dir))
        with self.assertRaisesRegex(be.BuildEnvError, "holds TEST keys"):
            be.field_keys("esp32dev", p.environ, p.dir, other)
        env = FakeEnv("esp32dev", p.dir, other)
        self.assertIsNone(be.apply(env, p.environ))
        self.assertEqual((env.exit_code, env.cppdefines), (1, []))
        env = FakeEnv("esp32dev", p.dir)
        self.assertIsNotNone(be.apply(env, p.environ))
        self.assertIsNone(env.exit_code)

    def test_commented_out_keys_and_markers_do_not_count(self):
        good = header(self.proj().points)
        k1 = good[good.index("inline constexpr uint8_t RELEASE_PUB_K1"):good.index("inline constexpr uint8_t RELEASE_PUB_K2")]
        fake = header({n: point("fake " + n) for n, _ in KEY_FILES})
        fk1 = fake[fake.index("inline constexpr uint8_t RELEASE_PUB_K1"):fake.index("inline constexpr uint8_t RELEASE_PUB_K2")]
        for why, text in (
                ("// K1", good.replace(k1, "// " + k1.rstrip("\n").replace("\n", "\n// ") + "\n")),
                ("/* K1 */", good.replace(k1, "/* " + k1 + " */")),
                ("/* K1 */ before a TEST K1", good.replace(k1, "/* " + k1 + " */\n" + fk1))):
            with self.subTest(why):
                p = self.proj(header_text=text)
                self.refused(p, "RELEASE_PUB_K1")
        hidden = good.replace("#define AGRISYNC_KEYS_FIELD 1", "/*\n#define AGRISYNC_KEYS_FIELD 1\n*/")
        self.refused(self.proj(header_text=hidden), "AGRISYNC_KEYS_FIELD")
        self.assertEqual(be.header_points("/* RELEASE_PUB_K1[65] = { 0x04 }; */\n" + good), be.header_points(good))
        self.assertEqual(be.header_points("// x */\n" + good), be.header_points(good))
        self.assertEqual(be.header_points("/* x // y */\n" + good), be.header_points(good))

    def test_bench_envs_unaffected(self):
        p = self.proj(marker="AGRISYNC_KEYS_TEST")
        for e in ("bench_wifi", "cell_bench", "bench_fs_selftest"):
            self.assertIsNone(p.check(e, {}), e)

    def test_committed_header_is_test_and_refused_for_the_field(self):
        with self.assertRaisesRegex(be.BuildEnvError, "holds TEST keys"):
            be.field_keys("esp32dev", {"AGRISYNC_KEYS_DIR": ROOT}, ROOT)
        for e in ("bench_wifi", "cell_bench", "bench_fs_selftest"):
            self.assertIsNone(be.field_keys(e, {}, ROOT), e)

    def test_denylist_covers_the_test_keys(self):
        with open(os.path.join(ROOT, "tools", "test_key_fps.txt")) as f:
            deny = be.parse_denylist(f.read())
        with open(os.path.join(ROOT, "src", "keys_pub.h")) as f:
            committed = be.header_points(f.read())
        self.assertEqual(sorted(committed), sorted(n for n, _ in KEY_FILES))
        for name, p in committed.items():
            self.assertIn(be.key_fp(p), deny, name)
        kd = os.path.join(PROTOCOL_DIR, "keys")
        pems = sorted(fn for fn in os.listdir(kd) if fn.endswith(".pub.pem"))
        self.assertEqual(len(pems), 3, pems)
        for fn in pems:
            self.assertIn(be.key_fp(be.pem_point(os.path.join(kd, fn))), deny, fn)

    def test_apply_stops_a_field_build(self):
        env = FakeEnv("esp32dev")
        self.assertIsNone(be.apply(env, {}))
        self.assertEqual((env.exit_code, env.cppdefines), (1, []))
        p = self.proj()
        env = FakeEnv("esp32dev", p.dir)
        self.assertIsNotNone(be.apply(env, p.environ))
        self.assertIsNone(env.exit_code)
        env = FakeEnv("cell_bench")
        self.assertIsNotNone(be.apply(env, {}))
        self.assertIsNone(env.exit_code)


class Apply(unittest.TestCase):
    def test_good_build(self):
        env = FakeEnv("cell_bench")
        cfg = be.apply(env, {"FW_VERSION": "1.7.2", "BENCH_FAULT": "ctor_abort", "DEVICE_ID": "box-1"})
        self.assertIsNone(env.exit_code)
        self.assertEqual(cfg["fault"], "ctor_abort")
        self.assertEqual(env.cppdefines, [("FIRMWARE_VERSION", '"1.7.2"'), ("DEVICE_ID", '"box-1"'), HOST_DEF,
                                          ("BENCH_IMAGE", 1), ("BENCH_FAULT_CTOR_ABORT", 1)])

    def test_bad_value_stops_the_build(self):
        cases = [("esp32dev", {"FW_VERSION": "1.8.0"}), ("bench_wifi", {"BENCH_FAULT": "boom"}),
                 ("esp32dev", {"DEVICE_ID": "a b"}), ("esp32dev", {"BENCH_FAULT": "ctor_abort"}),
                 ("bench_fs_selftest", {"BENCH_FAULT": "bad_chunk"}),
                 ("esp32dev", {"BENCH_CELL_HOST": "bench.example.org"}),
                 ("bench_fs_selftest", {"BENCH_CELL_HOST": "bench.example.org"}),
                 ("cell_bench", {"BENCH_CELL_HOST": "Bench.example.org"}),
                 ("esp32dev", {"PLATFORMIO_BUILD_FLAGS": "-DBENCH_FAULT_SETUP_HANG"}),
                 ("cell_bench", {"PLATFORMIO_BUILD_FLAGS": "-DBENCH_FAULT_SETUP_HANG"}),
                 ("esp32dev", {"PROV_SEQ0": "5 -DBENCH_FAULT_SETUP_HANG"}),
                 ("esp32dev", {"CELL_APN": "jionet -DBENCH_FAULT_SETUP_HANG"})]
        for pioenv, environ in cases:
            env = FakeEnv(pioenv)
            self.assertIsNone(be.apply(env, environ), (pioenv, environ))
            self.assertEqual(env.exit_code, 1, (pioenv, environ))
            self.assertEqual(env.cppdefines, [])

    def test_module_load_outside_scons_does_nothing(self):
        self.assertIsNone(be.env)


if __name__ == "__main__":
    unittest.main(verbosity=1)
