"""Unit tests for tools/build_env.py (the PlatformIO pre-script).
  python3 -I firmware/synthetic_wifi/tools/test_build_env.py
-I keeps the script's directory off sys.path, so build_env is loaded from its explicit path."""
import importlib.util
import os
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location("build_env", os.path.join(HERE, "build_env.py"))
be = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(be)


def q(v):
    return '"%s"' % v


FIELD = ("esp32dev", "bench_fs_selftest")
HOST_DEF = ("CELL_HOST", '"ingest.agrisync.tech"')


class FakeEnv:
    def __init__(self, pioenv="esp32dev"):
        self.cppdefines = []
        self.exit_code = None
        self.pioenv = pioenv

    def __getitem__(self, k):
        return {"PIOENV": self.pioenv}[k]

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
        for e in FIELD + ("bench_wifi", "cell_bench"):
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
        for e in FIELD + ("some_new_env", "", None):
            for f in be.FAULTS[1:] + ("boom", "NONE"):
                with self.assertRaises(be.BuildEnvError, msg=(e, f)) as cm:
                    be.resolve({"BENCH_FAULT": f}, e)
                self.assertIn("BENCH_FAULT", str(cm.exception))
                self.assertIn("field", str(cm.exception))
            for f in ("", "none"):
                self.assertEqual(be.resolve({"BENCH_FAULT": f}, e)["fault"], "none")

    def test_field_and_wifi_envs_refuse_a_host(self):
        for e in FIELD + ("bench_wifi", "some_new_env", None):
            for h in ("bench.example.org", "ingest.agrisync.tech", "Bad:1"):
                with self.assertRaises(be.BuildEnvError, msg=(e, h)) as cm:
                    be.resolve({"BENCH_CELL_HOST": h}, e)
                self.assertIn("BENCH_CELL_HOST", str(cm.exception))

    def test_bench_image_only_in_cell_bench(self):
        self.assertTrue(be.resolve({}, "cell_bench")["image"])
        for e in FIELD + ("bench_wifi", None):
            self.assertFalse(be.resolve({}, e)["image"])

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
        for e in FIELD + ("bench_wifi", "cell_bench", None):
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
            env = FakeEnv(e)
            be.apply(env, {"BENCH_FAULT": "none", "BENCH_CELL_HOST": ""})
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
        for e in FIELD + ("bench_wifi", "cell_bench"):
            for v in self.INJECT:
                with self.assertRaisesRegex(be.BuildEnvError, "PROV_SEQ0", msg=(e, v)):
                    be.resolve({"PROV_SEQ0": v}, e)

    def test_cell_apn_plain(self):
        for v in ("jionet", "airtelgprs.com", "x", "a-b_c.d"):
            self.assertEqual(be.resolve({"CELL_APN": v}, "esp32dev")["fault"], "none", v)
        for e in FIELD + ("bench_wifi", "cell_bench"):
            for v in ("jionet -DBENCH_FAULT_SETUP_HANG", 'x" -DBENCH_IMAGE "', "x'", "a b", "a\\b", "x" * 64,
                      "jio$net", "jionet\n"):
                with self.assertRaisesRegex(be.BuildEnvError, "CELL_APN", msg=(e, v)):
                    be.resolve({"CELL_APN": v}, e)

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
            be.apply(FakeEnv("esp32dev"), {"DEVICE_ID": "box-1"})
        self.assertIn("FIRMWARE_VERSION=1.7.0 (default: FW_VERSION unset) DEVICE_ID=box-1", out.getvalue())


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
