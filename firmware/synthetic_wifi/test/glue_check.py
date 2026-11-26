"""main.cpp glue the host suites cannot reach (run by test/run_all.sh).
  python3 -I -B firmware/synthetic_wifi/test/glue_check.py

main.cpp only builds for the ESP32, so its call sites into the tested logic are checked here, on the
comment-stripped source:
1. LINK_HOST (the host every link call uses): the conditional and #define lines of main.cpp are run
   through the host preprocessor; LINK_HOST must be CELL_HOST (TRANSPORT 2) or PI_HOST (TRANSPORT 1)
   unless BENCH_FAULT_BAD_HOST is defined, and "invalid.invalid" when it is (M20).
2. Call sites:
   comms_gate     commsCycle runs mlCommsGate (trial tick first) before any other return
   link_down      modemDown notes the link down to the trial (no link time while the modem is off)
   not_up         commsCycle's `if (!up)` branch (no registration) notes the link down, then ticks
   photo_acked    commsCycle calls photoService(acked) and nothing else (M12)
   photo_attempt  photoService runs its attempt through mlPhotoAttempt (charge before POST: M11, fix 5)
   cam_gpio       camSetup wraps the camera supply pin: s_camHw.gpio = camGpio (M17)
   cam_switch     cmdCamSwitch drops the supply pin before clearing Loads.cam (M4)
   acked_upload   batchCycle notes TRIAL_ACKED_UPLOAD on an ack, before acked = true (M23)
Each check first proves it fails on its mutant of the real main.cpp, so a broken check cannot pass."""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
MAIN = os.path.join(ROOT, "src", "main.cpp")
sys.path.insert(0, HERE)
from fault_guard_check import logical_lines, strip_comments  # noqa: E402

CXX = os.environ.get("CXX", "c++")
PP_KEEP = re.compile(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif|define|undef)\b")


# ---------------------------------------------------------------- 1. LINK_HOST
def link_host(text, defines):
    """What LINK_HOST expands to for main.cpp's conditionals and #defines under defines."""
    lines = [l for _, l in logical_lines(strip_comments(text)) if PP_KEEP.match(l)]
    src = "\n".join(lines) + "\nLINK_HOST_IS LINK_HOST\n"
    with tempfile.TemporaryDirectory() as t:
        p = os.path.join(t, "lh.cpp")
        with open(p, "w") as f:
            f.write(src)
        r = subprocess.run([CXX, "-E", "-P", "-w", "-x", "c++"] + ["-D" + d for d in defines] + [p],
                           capture_output=True, text=True)
    if r.returncode:
        return "<preprocessor failed: %s>" % r.stderr.strip()[:200]
    for line in r.stdout.splitlines():
        if line.startswith("LINK_HOST_IS "):
            return line[len("LINK_HOST_IS "):].strip()
    return "<none>"


CELL = 'CELL_HOST="cell.example.org"'
PI = 'PI_HOST="10.0.0.2:8717"'
LINK_CASES = (   # (defines, expected LINK_HOST)
    (("TRANSPORT=2", CELL), '"cell.example.org"'),
    (("TRANSPORT=2", CELL, "BENCH_IMAGE"), '"cell.example.org"'),
    (("TRANSPORT=2", CELL, "BENCH_IMAGE", "BENCH_FAULT_BAD_CHUNK"), '"cell.example.org"'),
    (("TRANSPORT=2", CELL, "BENCH_IMAGE", "BENCH_FAULT_CTOR_ABORT"), '"cell.example.org"'),
    (("TRANSPORT=2", CELL, "BENCH_IMAGE", 'BENCH_CELL_HOST="cell.example.org"'), '"cell.example.org"'),
    (("TRANSPORT=1", CELL, PI), '"10.0.0.2:8717"'),
    (("TRANSPORT=1", CELL, PI, "BENCH_FAULT_SETUP_HANG"), '"10.0.0.2:8717"'),
    (("TRANSPORT=2", CELL, "BENCH_IMAGE", "BENCH_FAULT_BAD_HOST"), '"invalid.invalid"'),
    (("TRANSPORT=1", CELL, PI, "BENCH_FAULT_BAD_HOST"), '"invalid.invalid"'),
)


def check_link_host(text):
    return ["LINK_HOST with -D%s is %s, not %s" % (" -D".join(d), got, want)
            for d, want in LINK_CASES for got in [link_host(text, d)] if got != want]


# ---------------------------------------------------------------- 2. call sites
def body(code, fn):
    """The brace body of `static <type> fn(...) {`, or None."""
    m = re.search(r"^static [\w:<> *&]+?\b%s\s*\([^)]*\)\s*\{" % re.escape(fn), code, re.M)
    if not m:
        return None
    i, depth = m.end() - 1, 0
    for j in range(i, len(code)):
        depth += {"{": 1, "}": -1}.get(code[j], 0)
        if depth == 0:
            return code[i:j + 1]
    return None


def _need(b, fn):
    if b is None:
        raise LookupError("%s() not found" % fn)
    return b


def comms_gate(code):
    b = _need(body(code, "commsCycle"), "commsCycle")
    g = re.search(r"if \(mlCommsGate\(\w+, now\) != CG_GO\) return", b)
    if not g:
        return "commsCycle does not run mlCommsGate(.., now) and return unless CG_GO"
    head = b[:g.start()]
    hooks = re.search(r"struct Gate \{.*?\} gh\{want\};", head, re.S)
    if not hooks:
        return "commsCycle has no Gate hooks (struct Gate { .. } gh{want};) before mlCommsGate"
    if not re.search(r"void trialTick\(uint32_t ms\) \{ ::trialTick\(ms\); \}", hooks.group(0)):
        return "commsCycle's gate hook trialTick does not call ::trialTick"
    rest = head[:hooks.start()] + head[hooks.end():]
    if re.search(r"\breturn\b", rest):
        return "commsCycle returns before mlCommsGate: the trial would not tick"
    return None


def link_down(code):
    b = _need(body(code, "modemDown"), "modemDown")
    return None if re.search(r"\btrialLinkUp\(false, millis\(\)\);", b) else "modemDown does not note the link down"


def not_up(code):
    b = _need(body(code, "commsCycle"), "commsCycle")
    m = re.search(r"\n  if \(!up\) \{(.*?)\n  \}", b, re.S)
    if not m:
        return "commsCycle has no `if (!up) {` branch"
    br = m.group(1)
    if not re.search(r"\btrialLinkUp\(false, millis\(\)\);[^{}]*?\btrialTick\(millis\(\)\);[^{}]*?\breturn\b", br):
        return "commsCycle's !up branch does not run trialLinkUp(false, millis()) then trialTick(millis()) before it returns"
    return None


def photo_acked(code):
    calls = re.findall(r"\bphotoService\(([^)]*)\)", _need(body(code, "commsCycle"), "commsCycle"))
    return None if calls == ["acked"] else "commsCycle calls photoService(%s), not photoService(acked)" % calls


def photo_attempt(code):
    b = _need(body(code, "photoService"), "photoService")
    if not re.search(r"\bmlPhotoAttempt\(h, readingsAcked\);", b):
        return "photoService does not run mlPhotoAttempt(h, readingsAcked)"
    if re.search(r"postPhoto17\(", b) and not re.search(r"int post\(\) \{[^}]*postPhoto17\(", b):
        return "photoService POSTs outside its mlPhotoAttempt post() hook"
    if not re.search(r"bool putTries\(const PhotoTries &t\) \{ return photoTriesPut\(pN, name, t\); \}", b):
        return "photoService's putTries hook does not return photoTriesPut's result"
    return None


def cam_gpio(code):
    b = _need(body(code, "camSetup"), "camSetup")
    m = re.search(r"s_camGpioReal = s_camHw\.gpio;\s*s_camHw\.gpio = camGpio;", b)
    return None if m else "camSetup does not wrap the camera pin (s_camGpioReal = s_camHw.gpio; s_camHw.gpio = camGpio;)"


def cam_switch(code):
    b = _need(body(code, "cmdCamSwitch"), "cmdCamSwitch")
    m = re.search(r"if \(on\) \{\s*digitalWrite\(PIN_CAM_EN, !CAM_EN_ON\);\s*loadsCamOff\(g_loads\);", b)
    return None if m else "cmdCamSwitch does not drop PIN_CAM_EN before loadsCamOff(g_loads)"


def acked_upload(code):
    b = _need(body(code, "batchCycle"), "batchCycle")
    m = re.search(r"onAcked\(a\);[^{}]*?\btrialNote\(TRIAL_ACKED_UPLOAD, millis\(\)\);[^{}]*?\backed = true;", b)
    return None if m else "batchCycle does not note TRIAL_ACKED_UPLOAD between onAcked(a) and acked = true"


CHECKS = {   # name: (check, one mutant of the real source it must catch)
    "comms_gate": (comms_gate, [
        ("  if (mlCommsGate(gh, now) != CG_GO) return 60000;",
         "  if (!want) return 60000;\n  if (mlCommsGate(gh, now) != CG_GO) return 60000;"),
        ("void trialTick(uint32_t ms) { ::trialTick(ms); }", "void trialTick(uint32_t) {}")]),
    "link_down": (link_down, [("  trialLinkUp(false, millis());           // modem off", "  // modem off")]),
    "not_up": (not_up, [
        ("    trialLinkUp(false, millis());         // no registration: no link time\n", ""),
        ("    g_failStreak++;\n    trialLinkUp(false, millis());         // no registration: no link time\n"
         "    trialTick(millis());\n", "    g_failStreak++;\n    trialLinkUp(false, millis());         "
         "// no registration: no link time\n"),
        ("    trialLinkUp(false, millis());         // no registration: no link time\n    trialTick(millis());\n",
         "    trialTick(millis());\n    trialLinkUp(false, millis());         // no registration: no link time\n")]),
    "photo_acked": (photo_acked, [("  photoService(acked);", "  photoService(true);")]),
    "photo_attempt": (photo_attempt, [
        ("  mlPhotoAttempt(h, readingsAcked);", "  mlPhotoAttempt(h, true);"),
        ("bool putTries(const PhotoTries &t) { return photoTriesPut(pN, name, t); }",
         "bool putTries(const PhotoTries &t) { photoTriesPut(pN, name, t); return true; }")]),
    "cam_gpio": (cam_gpio, [("  s_camHw.gpio = camGpio;\n", "\n")]),
    "cam_switch": (cam_switch, [
        ("      digitalWrite(PIN_CAM_EN, !CAM_EN_ON);\n      loadsCamOff(g_loads);",
         "      loadsCamOff(g_loads);\n      digitalWrite(PIN_CAM_EN, !CAM_EN_ON);")]),
    "acked_upload": (acked_upload, [("      trialNote(TRIAL_ACKED_UPLOAD, millis());\n", "")]),
}
LINK_MUTANTS = (   # M20 and its kin
    ("#define LINK_HOST TRANSPORT_HOST\n#endif\n",   # M20: the bad host out of its #if
     '#define LINK_HOST TRANSPORT_HOST\n#endif\n#undef LINK_HOST\n#define LINK_HOST "invalid.invalid"\n'),
    ("#if defined(BENCH_FAULT_BAD_HOST)\n#define LINK_HOST", "#if !defined(BENCH_FAULT_BAD_HOST)\n#define LINK_HOST"),
    ("#else\n#define LINK_HOST TRANSPORT_HOST\n#endif", '#else\n#define LINK_HOST "invalid.invalid"\n#endif'),
    ("#else\n#define LINK_HOST TRANSPORT_HOST\n#endif", "#else\n#define LINK_HOST CELL_HOST\n#endif"),
    ("#define TRANSPORT_HOST PI_HOST\n", "#define TRANSPORT_HOST CELL_HOST\n"),
    ("#if defined(BENCH_FAULT_BAD_HOST)\n#define LINK_HOST",   # the bench host image takes the fault host
     "#if defined(BENCH_FAULT_BAD_HOST) || defined(BENCH_CELL_HOST)\n#define LINK_HOST"),
)


def run_checks(text):
    code = strip_comments(text)
    errs = []
    for name, (fn, _) in CHECKS.items():
        try:
            e = fn(code)
        except LookupError as x:
            e = str(x)
        if e:
            errs.append("%s: %s" % (name, e))
    return errs + ["link_host: " + e for e in check_link_host(text)]


def mutate(text, old, new):
    assert text.count(old) == 1, "mutant anchor not found once in main.cpp: %r" % old[:60]
    return text.replace(old, new)


def self_test(text):
    for name, (fn, mutants) in CHECKS.items():
        for old, new in mutants:
            mt = strip_comments(mutate(text, old, new))
            try:
                caught = fn(mt) is not None
            except LookupError:
                caught = True
            assert caught, "self-test: %s missed its mutant %r" % (name, new[:60])
    for old, new in LINK_MUTANTS:
        assert check_link_host(mutate(text, old, new)), "self-test: link_host missed %r" % new[:60]


def main():
    with open(MAIN, encoding="utf-8") as f:
        text = f.read()
    self_test(text)
    errs = run_checks(text)
    if errs:
        print("glue check FAILED:")
        print("\n".join("  " + e for e in errs))
        return 1
    print("glue check: LINK_HOST over %d builds, %d call sites, each check caught its mutants"
          % (len(LINK_CASES), len(CHECKS)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
