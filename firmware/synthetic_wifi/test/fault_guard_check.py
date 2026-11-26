"""Static proof that a default build carries no bench fault code (run by test/run_all.sh).
  python3 -I firmware/synthetic_wifi/test/fault_guard_check.py

1. Every BENCH_FAULT_ token in src/*.h and src/*.cpp (comments stripped) is on a preprocessor
   conditional line, or inside a branch whose condition is positive: #ifdef BENCH_FAULT_X, or
   #if / #elif made only of defined(BENCH_FAULT_X) terms joined by ||. An #else, an #ifndef or a
   negated test is not a guard: its body would be in the default build.
2. tools/build_env.py with an empty environment defines no BENCH_FAULT_ macro.
3. platformio.ini sets no BENCH_FAULT_ flag (the faults come only from build_env.py).
The checker tests itself on known-bad inputs first, so a broken checker cannot pass silently."""
import glob
import importlib.util
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TOKEN = re.compile(r"\bBENCH_FAULT_\w+")
TERM = r"defined\s*\(\s*BENCH_FAULT_\w+\s*\)"
POSITIVE_IF = re.compile(r"(%s)(\s*\|\|\s*%s)*" % (TERM, TERM))
DIRECTIVE = re.compile(r"\s*#\s*(\w+)\s*(.*)")


def strip_comments(text):
    """Blank out // and /* */ comments, keeping newlines and string literals."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
        elif text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * text.count("\n", i, j))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def logical_lines(text):
    """(line number, text) with backslash continuations joined."""
    buf, start = "", None
    for no, line in enumerate(text.split("\n"), 1):
        if start is None:
            start = no
        if line.endswith("\\"):
            buf += line[:-1] + " "
            continue
        yield start, buf + line
        buf, start = "", None


def positive(kind, cond):
    cond = cond.strip()
    if kind == "ifdef":
        return re.fullmatch(r"BENCH_FAULT_\w+", cond) is not None
    if kind in ("if", "elif"):
        return POSITIVE_IF.fullmatch(cond) is not None
    return False


def violations(text, name="<text>"):
    bad, stack = [], []   # stack: one bool per open #if (is the current branch a positive guard)
    for no, line in logical_lines(strip_comments(text)):
        m = DIRECTIVE.match(line)
        if m:
            kind, rest = m.group(1), m.group(2)
            if kind in ("if", "ifdef", "ifndef"):
                stack.append(positive(kind, rest))
                continue
            if kind == "elif":
                if stack:
                    stack[-1] = positive(kind, rest)
                continue
            if kind == "else":
                if stack:
                    stack[-1] = False
                continue
            if kind == "endif":
                if stack:
                    stack.pop()
                continue
        if TOKEN.search(line) and not any(stack):
            bad.append("%s:%d: unguarded %s" % (name, no, TOKEN.search(line).group(0)))
    if stack:
        bad.append("%s: unterminated #if" % name)
    return bad


def self_test():
    ok = "#if defined(BENCH_FAULT_A)\nint x = BENCH_FAULT_A;\n#endif\n#ifdef BENCH_FAULT_B\nf(BENCH_FAULT_B);\n#endif\n"
    ok += "#if defined(BENCH_FAULT_A) || defined(BENCH_FAULT_B)\ng(BENCH_FAULT_A);\n#endif\n"
    ok += "// BENCH_FAULT_C in a comment\n/* BENCH_FAULT_D\n */\n"
    ok += "#if defined(BENCH_FAULT_A)\n#elif defined(BENCH_FAULT_B)\nh(BENCH_FAULT_B);\n#endif\n"
    ok += "#if X\n#if defined(BENCH_FAULT_A)\nk(BENCH_FAULT_A);\n#endif\n#endif\n"
    assert violations(ok) == [], violations(ok)
    for bad in ("int x = BENCH_FAULT_A;\n",
                "#ifndef BENCH_FAULT_A\nf(BENCH_FAULT_A);\n#endif\n",
                "#if defined(BENCH_FAULT_A)\n#else\nf(BENCH_FAULT_A);\n#endif\n",
                "#if !defined(BENCH_FAULT_A)\nf(BENCH_FAULT_A);\n#endif\n",
                "#if defined(BENCH_FAULT_A) || X\nf(BENCH_FAULT_A);\n#endif\n",
                "#if defined(BENCH_FAULT_A)\n#elif X\nf(BENCH_FAULT_A);\n#endif\n",
                "#if X\nf(BENCH_FAULT_A);\n#endif\n",
                '#if defined(BENCH_FAULT_A)\n#endif\nf(BENCH_FAULT_A); // x\n'):
        assert violations(bad), bad


def main():
    self_test()
    errs = []
    files = sorted(glob.glob(os.path.join(ROOT, "src", "*.h")) + glob.glob(os.path.join(ROOT, "src", "*.cpp")))
    for path in files:
        with open(path, encoding="utf-8") as f:
            errs += violations(f.read(), os.path.relpath(path, ROOT))
    spec = importlib.util.spec_from_file_location("build_env", os.path.join(ROOT, "tools", "build_env.py"))
    be = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(be)
    dflt = be.defines(be.resolve({}), lambda v: '"%s"' % v)
    errs += ["build_env.py default defines %s" % n for n, _ in dflt if n.startswith("BENCH_FAULT")]
    with open(os.path.join(ROOT, "platformio.ini"), encoding="utf-8") as f:
        ini = [l for l in f.read().split("\n") if not l.lstrip().startswith(";")]
    errs += ["platformio.ini sets %s" % m.group(0) for l in ini for m in [TOKEN.search(l)] if m]
    if errs:
        print("fault guard check FAILED:")
        print("\n".join("  " + e for e in errs))
        return 1
    print("fault guard check: %d source files, no unguarded BENCH_FAULT_ use; default build defines none" % len(files))
    return 0


if __name__ == "__main__":
    sys.exit(main())
