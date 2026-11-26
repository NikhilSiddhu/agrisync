"""Static proof that a field build carries no bench image code (run by test/run_all.sh).
  python3 -I -B firmware/synthetic_wifi/test/fault_guard_check.py

The bench macros are BENCH_FAULT_*, BENCH_IMAGE* and BENCH_CELL_HOST* (from tools/build_env.py).
1. src/*.h and src/*.cpp, comments stripped:
   a. every preprocessor conditional that mentions a bench macro is a positive guard, exactly
      #if defined(BENCH_X) or #ifdef BENCH_X: no #ifndef, no !, no || or && mixes, no #elif;
      the one exception is the ">1 fault" #error test (WHITELIST, matched exactly);
   b. a conditional group opened by a bench conditional has no #else and no #elif (nesting is
      tracked, so an inner plain #if / #else inside a guard is fine);
   c. every other use of a bench macro sits inside a positive guard.
2. tools/build_env.py defines no bench macro for a field env (esp32dev, bench_fs_selftest, an
   unknown or missing env), and CELL_HOST is the field host there.
3. platformio.ini (non-comment lines) names no BENCH_FAULT / BENCH_IMAGE / BENCH_CELL_HOST, with no
   word boundary (so -DBENCH_FAULT_X is caught), and does not define CELL_HOST (build_env.py is its
   one source).
4. No PLATFORMIO_*FLAGS* variable in this environment names a bench macro.
The checker tests itself on known-bad inputs first, so a broken checker cannot pass silently."""
import glob
import importlib.util
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
MACRO = r"BENCH_(?:FAULT|IMAGE|CELL_HOST)\w*"
TOKEN = re.compile(r"\b" + MACRO)
INI_TOKEN = re.compile(r"BENCH_(?:FAULT|IMAGE|CELL_HOST)")   # no \b: -DBENCH_FAULT_X
INI_CELL_HOST = re.compile(r"-D\s*CELL_HOST\b")
POSITIVE = {"if": re.compile(r"defined\s*\(\s*(%s)\s*\)" % MACRO), "ifdef": re.compile(MACRO)}
DIRECTIVE = re.compile(r"\s*#\s*(\w+)\s*(.*)")
WHITELIST = ("(defined(BENCH_FAULT_CTOR_ABORT) + defined(BENCH_FAULT_SETUP_HANG) + defined(BENCH_FAULT_BAD_HOST) "
             "+ defined(BENCH_FAULT_BAD_CHUNK)) > 1")
FIELD_ENVS = ("esp32dev", "bench_fs_selftest", "unknown_env", None)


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


def norm(cond):
    return " ".join(cond.split())


def positive(kind, cond):
    pat = POSITIVE.get(kind)
    return pat is not None and pat.fullmatch(cond.strip()) is not None


def violations(text, name="<text>"):
    bad = []
    stack = []   # one [guard, bench] per open #if: is the current branch a positive guard; is it a bench group
    for no, line in logical_lines(strip_comments(text)):
        m = DIRECTIVE.match(line)
        if m and m.group(1) in ("if", "ifdef", "ifndef", "elif", "else", "endif"):
            kind, rest = m.group(1), m.group(2)
            mentions = TOKEN.search(rest) is not None
            if kind in ("if", "ifdef", "ifndef"):
                guard = mentions and positive(kind, rest)
                if mentions and not guard and not (kind == "if" and norm(rest) == WHITELIST):
                    bad.append("%s:%d: #%s on a bench macro is not a positive #if defined(...) / #ifdef: %s"
                               % (name, no, kind, norm(rest)))
                stack.append([guard, mentions])
                continue
            if kind == "endif":
                if stack:
                    stack.pop()
                else:
                    bad.append("%s:%d: #endif without #if" % (name, no))
                continue
            # #elif / #else
            if mentions:
                bad.append("%s:%d: #%s on a bench macro: %s" % (name, no, kind, norm(rest)))
            if stack and stack[-1][1]:
                bad.append("%s:%d: #%s in a bench guard group" % (name, no, kind))
            if stack:
                stack[-1] = [False, stack[-1][1] or mentions]
            continue
        if TOKEN.search(line) and not any(g for g, _ in stack):
            bad.append("%s:%d: unguarded %s" % (name, no, TOKEN.search(line).group(0)))
    if stack:
        bad.append("%s: unterminated #if" % name)
    return bad


def ini_violations(text):
    lines = [l for l in text.split("\n") if not l.lstrip().startswith((";", "#"))]
    errs = ["platformio.ini names %s: %s" % (m.group(0), l.strip()) for l in lines for m in [INI_TOKEN.search(l)] if m]
    errs += ["platformio.ini defines CELL_HOST (build_env.py is its one source): %s" % l.strip()
             for l in lines if INI_CELL_HOST.search(l)]
    return errs


def environ_violations(environ):
    return ["%s=%r names a bench macro" % (k, v) for k, v in sorted(environ.items())
            if k.startswith("PLATFORMIO_") and "FLAGS" in k and INI_TOKEN.search(v or "")]


def self_test():
    ok = "#if defined(BENCH_FAULT_A)\nint x = BENCH_FAULT_A;\n#endif\n#ifdef BENCH_FAULT_B\nf(BENCH_FAULT_B);\n#endif\n"
    ok += "// BENCH_FAULT_C in a comment\n/* BENCH_FAULT_D\n */\n"
    ok += "#if defined(BENCH_IMAGE)\nputs(BENCH_IMAGE_BANNER);\n#endif\n"
    ok += "#if defined( BENCH_CELL_HOST )\n#define H BENCH_CELL_HOST\n#endif\n"
    ok += "#if X\n#if defined(BENCH_FAULT_A)\nk(BENCH_FAULT_A);\n#endif\n#else\ny();\n#endif\n"
    # nested: a plain #if / #else inside a guard is still inside the guard
    ok += "#if defined(BENCH_FAULT_A)\n#if X\nk(BENCH_FAULT_A);\n#else\nj(BENCH_FAULT_A);\n#endif\n#endif\n"
    ok += "#if " + WHITELIST + "\n#error \"at most one\"\n#endif\n"
    ok += "#if (defined(BENCH_FAULT_CTOR_ABORT) + defined(BENCH_FAULT_SETUP_HANG) + defined(BENCH_FAULT_BAD_HOST) + \\\n" \
          "     defined(BENCH_FAULT_BAD_CHUNK)) > 1\n#error \"x\"\n#endif\n"
    ok += '#if defined(BENCH_FAULT_A)\nputs("BENCH_FAULT_A in a string");\n#endif\n'
    assert violations(ok) == [], violations(ok)
    bads = {
        "plain use": "int x = BENCH_FAULT_A;\n",
        "use in a string": 'puts("BENCH_FAULT_A");\n',
        "F8 #if !defined, body without a macro": "#if !defined(BENCH_FAULT_A)\nhang();\n#endif\n",
        "F9 #ifndef, body without a macro": "#ifndef BENCH_FAULT_A\nhang();\n#endif\n",
        "F10 || mix": "#if defined(BENCH_FAULT_A) || X\nhang();\n#endif\n",
        "F10 || of two macros": "#if defined(BENCH_FAULT_A) || defined(BENCH_FAULT_B)\nhang();\n#endif\n",
        "F10 ! form": "#if !(defined(BENCH_FAULT_A))\nhang();\n#endif\n",
        "&& mix": "#if defined(BENCH_FAULT_A) && X\nhang();\n#endif\n",
        "#if BENCH_X (value test)": "#if BENCH_FAULT_A\nhang();\n#endif\n",
        "F13 #else in a bench group": "#if defined(BENCH_FAULT_A)\nf();\n#else\nhang();\n#endif\n",
        "F13 #elif X in a bench group": "#if defined(BENCH_FAULT_A)\n#elif X\nhang();\n#endif\n",
        "#elif defined(bench) in a bench group": "#if defined(BENCH_FAULT_A)\n#elif defined(BENCH_FAULT_B)\nh();\n#endif\n",
        "#elif defined(bench) in a plain group": "#if X\n#elif defined(BENCH_FAULT_B)\nh();\n#endif\n",
        "nested: #else of the outer bench group": "#if defined(BENCH_FAULT_A)\n#if X\nk();\n#else\nj();\n#endif\n"
                                                  "#else\nhang();\n#endif\n",
        "nested: inner bench group #else inside a plain #if": "#if X\n#if defined(BENCH_IMAGE)\n#else\nhang();\n"
                                                              "#endif\n#endif\n",
        "nested: inner #ifndef inside a guard": "#if defined(BENCH_FAULT_A)\n#ifndef BENCH_FAULT_B\nhang();\n#endif\n#endif\n",
        "#else in the whitelisted group": "#if " + WHITELIST + "\n#error \"x\"\n#else\nhang();\n#endif\n",
        "whitelist is exact": "#if (defined(BENCH_FAULT_CTOR_ABORT) + defined(BENCH_FAULT_SETUP_HANG)) > 1\nhang();\n#endif\n",
        "whitelisted line does not guard": "#if " + WHITELIST + "\nf(BENCH_FAULT_A);\n#endif\n",
        "plain #if": "#if X\nf(BENCH_FAULT_A);\n#endif\n",
        "after #endif": '#if defined(BENCH_FAULT_A)\n#endif\nf(BENCH_FAULT_A); // x\n',
        "BENCH_IMAGE unguarded": "puts(BENCH_IMAGE_BANNER);\n",
        "BENCH_CELL_HOST #ifndef": "#ifndef BENCH_CELL_HOST\nx();\n#endif\n",
        "unterminated": "#if defined(BENCH_FAULT_A)\n",
    }
    for what, bad in bads.items():
        assert violations(bad), "self-test missed: " + what
    assert ini_violations("[env:x]\nbuild_flags =\n    -DBENCH_FAULT_SETUP_HANG\n"), "F6"
    assert ini_violations("build_flags = -DX -D BENCH_FAULT_BAD_HOST=1\n")
    assert ini_violations("build_flags = -DBENCH_IMAGE\n") and ini_violations("  -DBENCH_CELL_HOST='\"a.b\"'\n")
    assert ini_violations("    -DCELL_HOST='\"ingest.agrisync.tech\"'\n")
    assert ini_violations("; BENCH_FAULT=x in a comment\n  ; -DBENCH_FAULT_A\n# BENCH_IMAGE\n") == []
    assert environ_violations({"PLATFORMIO_BUILD_FLAGS": "-DBENCH_FAULT_SETUP_HANG"})
    assert environ_violations({"PLATFORMIO_SRC_BUILD_FLAGS": "-DBENCH_IMAGE"})
    assert environ_violations({"PLATFORMIO_BUILD_FLAGS": "-DMODEM_TRACE=1", "BENCH_FAULT": "x"}) == []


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
    for pioenv in FIELD_ENVS:
        d = be.defines(be.resolve({}, pioenv), lambda v: '"%s"' % v)
        errs += ["build_env.py defines %s for field env %s" % (n, pioenv) for n, _ in d if n.startswith("BENCH")]
        if ("CELL_HOST", '"ingest.agrisync.tech"') not in d:
            errs.append("build_env.py: field env %s has no CELL_HOST=ingest.agrisync.tech" % pioenv)
    with open(os.path.join(ROOT, "platformio.ini"), encoding="utf-8") as f:
        errs += ini_violations(f.read())
    errs += environ_violations(os.environ)
    if errs:
        print("fault guard check FAILED:")
        print("\n".join("  " + e for e in errs))
        return 1
    print("fault guard check: %d source files, every bench macro use positively guarded, no #else/#elif in a "
          "bench group; field envs define none" % len(files))
    return 0


if __name__ == "__main__":
    sys.exit(main())
