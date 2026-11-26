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


class FakeEnv:
    def __init__(self):
        self.cppdefines = []
        self.exit_code = None

    def StringifyMacro(self, v):
        return q(v)

    def Append(self, CPPDEFINES):
        self.cppdefines.extend(CPPDEFINES)

    def Exit(self, code):
        self.exit_code = code


class Resolve(unittest.TestCase):
    def test_defaults(self):
        self.assertEqual(be.resolve({}), {"version": "1.7.0", "fault": "none", "device": "esp32-smoke-01"})

    def test_empty_values_take_defaults(self):
        self.assertEqual(be.resolve({"FW_VERSION": "", "BENCH_FAULT": "", "DEVICE_ID": ""}), be.resolve({}))

    def test_good_versions(self):
        for v in ("1.7.0", "1.7.1", "1.7.6", "1.7.42", "1.7.999"):
            self.assertEqual(be.resolve({"FW_VERSION": v})["version"], v)

    def test_bad_versions(self):
        for v in ("1.7", "1.7.", "1.7.1000", "1.8.0", "2.7.1", "1.7.1a", " 1.7.1", "1.7.1\n", "1x7.1",
                  "v1.7.1", "1.7.-1", "1.7.1.0", '1.7.1"', "1.7.1;rm"):
            with self.assertRaises(be.BuildEnvError, msg=v) as cm:
                be.resolve({"FW_VERSION": v})
            self.assertIn("FW_VERSION", str(cm.exception))

    def test_faults(self):
        for f in be.FAULTS:
            self.assertEqual(be.resolve({"BENCH_FAULT": f})["fault"], f)
        self.assertEqual(be.FAULTS, ("none", "ctor_abort", "setup_hang", "bad_host", "bad_chunk"))

    def test_bad_faults(self):
        for f in ("NONE", "Ctor_abort", "ctor-abort", "abort", "bad_host ", "1", "bad_chunk,bad_host"):
            with self.assertRaises(be.BuildEnvError, msg=f) as cm:
                be.resolve({"BENCH_FAULT": f})
            self.assertIn("BENCH_FAULT", str(cm.exception))

    def test_device_ids(self):
        for d in ("esp32-smoke-01", "A", "box-07", "x" * 32):
            self.assertEqual(be.resolve({"DEVICE_ID": d})["device"], d)
        for d in ("x" * 33, "box_07", "box 07", 'b"x', "box.07", "b\\x", "bøx"):
            with self.assertRaises(be.BuildEnvError, msg=d) as cm:
                be.resolve({"DEVICE_ID": d})
            self.assertIn("DEVICE_ID", str(cm.exception))


class Defines(unittest.TestCase):
    def test_default_has_no_fault(self):
        d = be.defines(be.resolve({}), q)
        self.assertEqual(d, [("FIRMWARE_VERSION", '"1.7.0"'), ("DEVICE_ID", '"esp32-smoke-01"')])
        self.assertFalse(any(name.startswith("BENCH_FAULT") for name, _ in d))

    def test_each_fault_defines_exactly_its_macro(self):
        for f in be.FAULTS[1:]:
            d = be.defines(be.resolve({"BENCH_FAULT": f, "FW_VERSION": "1.7.2"}), q)
            self.assertEqual([n for n, _ in d if n.startswith("BENCH_FAULT")], ["BENCH_FAULT_" + f.upper()])
            self.assertIn(("FIRMWARE_VERSION", '"1.7.2"'), d)


class Apply(unittest.TestCase):
    def test_good_build(self):
        env = FakeEnv()
        cfg = be.apply(env, {"FW_VERSION": "1.7.2", "BENCH_FAULT": "ctor_abort", "DEVICE_ID": "box-1"})
        self.assertIsNone(env.exit_code)
        self.assertEqual(cfg["fault"], "ctor_abort")
        self.assertEqual(env.cppdefines, [("FIRMWARE_VERSION", '"1.7.2"'), ("DEVICE_ID", '"box-1"'),
                                          ("BENCH_FAULT_CTOR_ABORT", 1)])

    def test_bad_value_stops_the_build(self):
        for environ in ({"FW_VERSION": "1.8.0"}, {"BENCH_FAULT": "boom"}, {"DEVICE_ID": "a b"}):
            env = FakeEnv()
            self.assertIsNone(be.apply(env, environ))
            self.assertEqual(env.exit_code, 1)
            self.assertEqual(env.cppdefines, [])

    def test_module_load_outside_scons_does_nothing(self):
        self.assertIsNone(be.env)


if __name__ == "__main__":
    unittest.main(verbosity=1)
