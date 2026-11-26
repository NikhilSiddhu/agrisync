"""Static proof that a field build carries no bench image code (run by test/run_all.sh).
  python3 -I -B firmware/synthetic_wifi/test/fault_guard_check.py

The bench macros are BENCH_FAULT_*, BENCH_IMAGE* and BENCH_CELL_HOST* (from tools/build_env.py).
1. every .h / .cpp under src/ (recursively), comments stripped:
   a. every preprocessor conditional that mentions a bench macro is a positive guard, exactly
      #if defined(BENCH_X) or #ifdef BENCH_X: no #ifndef, no !, no || or && mixes, no #elif;
      the exceptions are the three #error tests in main.cpp (WHITELIST, matched exactly), and each
      of them must be in main.cpp as `#if <it>` then `#error` (missing_errors);
   b. a conditional group opened by a bench conditional has no #else and no #elif (nesting is
      tracked, so an inner plain #if / #else inside a guard is fine); the one exception is main.cpp's
      LINK_HOST group (ELSE_OK: #if defined(BENCH_FAULT_BAD_HOST) ... #else, whose body is exactly
      "#define LINK_HOST TRANSPORT_HOST");
   c. every other use of a bench macro sits inside a positive guard;
   d. a name #defined inside a bench group (BENCH_FAULT_NAME, or any other) is a bench name too,
      across files, to a fixed point; a name the ELSE_OK #else also defines (LINK_HOST) is not.
2. tools/build_env.py defines no bench macro for a field env (esp32dev, an unknown or missing env),
   and CELL_HOST is the field host there (bench_fs_selftest is a bench image: TEST keys, BENCH_IMAGE).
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
             "+ defined(BENCH_FAULT_BAD_CHUNK)) > 1",
             "TRANSPORT == 2 && (defined(BENCH_FAULT_CTOR_ABORT) || defined(BENCH_FAULT_SETUP_HANG) || "
             "defined(BENCH_FAULT_BAD_HOST) || defined(BENCH_FAULT_BAD_CHUNK) || defined(BENCH_CELL_HOST)) && "
             "!defined(BENCH_IMAGE)",
             "TRANSPORT == 2 && defined(AGRISYNC_KEYS_TEST) && !defined(BENCH_IMAGE)")
ELSE_OK = ("defined(BENCH_FAULT_BAD_HOST)", "#define LINK_HOST TRANSPORT_HOST")
DEFINE = re.compile(r"\s*#\s*define\s+(\w+)")
FIELD_ENVS = ("esp32dev", "unknown_env", None)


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


def bench_re(derived=()):
    alt = "|".join([MACRO] + [re.escape(n) for n in sorted(derived)])
    return re.compile(r"\b(?:%s)\b" % alt) if derived else TOKEN, alt


def positive(kind, cond, alt=MACRO):
    pat = {"if": re.compile(r"defined\s*\(\s*(?:%s)\s*\)" % alt), "ifdef": re.compile("(?:%s)" % alt)}.get(kind)
    return pat is not None and pat.fullmatch(cond.strip()) is not None


def _scan(text, name, derived=()):
    """(violations, names #defined inside a bench group) for one file."""
    tok, alt = bench_re(derived)
    bad, defs = [], set()
    lines = list(logical_lines(strip_comments(text)))
    code = [(no, l) for no, l in lines if l.strip()]
    stack = []   # per open #if: [guard, bench, cond, defs in this group, else_ok]
    for i, (no, line) in enumerate(code):
        m = DIRECTIVE.match(line)
        if m and m.group(1) in ("if", "ifdef", "ifndef", "elif", "else", "endif"):
            kind, rest = m.group(1), m.group(2)
            mentions = tok.search(rest) is not None
            if kind in ("if", "ifdef", "ifndef"):
                guard = mentions and positive(kind, rest, alt)
                if mentions and not guard and not (kind == "if" and norm(rest) in WHITELIST):
                    bad.append("%s:%d: #%s on a bench macro is not a positive #if defined(...) / #ifdef: %s"
                               % (name, no, kind, norm(rest)))
                stack.append([guard, mentions, norm(rest) if kind == "if" else "", set(), False])
                continue
            if kind == "endif":
                if stack:
                    top = stack.pop()
                    if top[4]:   # ELSE_OK: what its #else defines is in every image, not a bench name
                        defs.difference_update({ELSE_OK[1].split()[1]})
                else:
                    bad.append("%s:%d: #endif without #if" % (name, no))
                continue
            # #elif / #else
            if mentions:
                bad.append("%s:%d: #%s on a bench macro: %s" % (name, no, kind, norm(rest)))
            else_ok = (kind == "else" and stack and stack[-1][2] == ELSE_OK[0] and not stack[-1][4]
                       and i + 2 < len(code) and norm(code[i + 1][1]) == ELSE_OK[1]
                       and DIRECTIVE.match(code[i + 2][1]) and DIRECTIVE.match(code[i + 2][1]).group(1) == "endif")
            if stack and stack[-1][1] and not else_ok:
                bad.append("%s:%d: #%s in a bench guard group" % (name, no, kind))
            if stack:
                stack[-1] = [False, stack[-1][1] or mentions, stack[-1][2], stack[-1][3], else_ok]
            continue
        d = DEFINE.match(line)
        if d and any(b for _, b, _, _, _ in stack):
            defs.add(d.group(1))
        if tok.search(line) and not any(g for g, _, _, _, _ in stack):
            bad.append("%s:%d: unguarded %s" % (name, no, tok.search(line).group(0)))
    if stack:
        bad.append("%s: unterminated #if" % name)
    return bad, defs


def check_sources(files):
    """files: {name: text}. Violations over all of them, with derived bench names to a fixed point."""
    derived = set()
    while True:
        found = set()
        for name, text in files.items():
            found |= _scan(text, name, derived)[1]
        found = {n for n in found if not re.fullmatch(MACRO, n)}
        if found <= derived:
            break
        derived |= found
    bad = []
    for name, text in sorted(files.items()):
        bad += _scan(text, name, derived)[0]
    return bad, derived


def violations(text, name="<text>"):
    return check_sources({name: text})[0]


def source_files(root):
    """Every .h / .cpp under root/src, at any depth."""
    src = os.path.join(root, "src")
    return sorted(glob.glob(os.path.join(src, "**", "*.h"), recursive=True)
                  + glob.glob(os.path.join(src, "**", "*.cpp"), recursive=True))


def missing_errors(text, name="main.cpp"):
    """Each WHITELIST condition must be in text as `#if <it>` directly followed by `#error`."""
    code = [l for _, l in logical_lines(strip_comments(text)) if l.strip()]
    have = {norm(m.group(2)) for i, l in enumerate(code[:-1]) for m in [DIRECTIVE.match(l)]
            if m and m.group(1) == "if" and re.match(r"\s*#\s*error\b", code[i + 1])}
    return ["%s has no `#if %s` / #error" % (name, w) for w in WHITELIST if w not in have]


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
    ok += "".join("#if " + w + "\n#error \"x\"\n#endif\n" for w in WHITELIST)
    ok += "#if TRANSPORT == 2 && (defined(BENCH_FAULT_CTOR_ABORT) || defined(BENCH_FAULT_SETUP_HANG) || \\\n" \
          "     defined(BENCH_FAULT_BAD_HOST) || defined(BENCH_FAULT_BAD_CHUNK) || defined(BENCH_CELL_HOST)) && \\\n" \
          "     !defined(BENCH_IMAGE)\n#error \"x\"\n#endif\n"
    link = "#if defined(BENCH_FAULT_BAD_HOST)\n#define LINK_HOST \"invalid.invalid\"\n#else\n" \
           "#define LINK_HOST TRANSPORT_HOST\n#endif\nrelink(LINK_HOST);\n"
    ok += link
    # a derived name used inside its own (derived) positive guard
    ok += "#if defined(BENCH_FAULT_A)\n#define HANG_MS 5\n#endif\n#if defined(HANG_MS)\nsleep(HANG_MS);\n#endif\n"
    ok += "#if (defined(BENCH_FAULT_CTOR_ABORT) + defined(BENCH_FAULT_SETUP_HANG) + defined(BENCH_FAULT_BAD_HOST) + \\\n" \
          "     defined(BENCH_FAULT_BAD_CHUNK)) > 1\n#error \"x\"\n#endif\n"
    ok += '#if defined(BENCH_FAULT_A)\nputs("BENCH_FAULT_A in a string");\n#endif\n'
    assert violations(ok) == [], violations(ok)
    assert missing_errors(ok) == [], missing_errors(ok)
    req = "".join("#if " + w + "\n#error \"x\"\n#endif\n" for w in WHITELIST)
    assert missing_errors(req) == []
    for w in WHITELIST:   # each #error is required, not just allowed
        assert missing_errors(req.replace("#if " + w + "\n#error", "#if " + w + "\nx();")), "missing: " + w
    assert missing_errors(req.replace("defined(AGRISYNC_KEYS_TEST)", "defined(AGRISYNC_KEYS_FIELD)"))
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
        "#else in the whitelisted group": "#if " + WHITELIST[0] + "\n#error \"x\"\n#else\nhang();\n#endif\n",
        "#else in the 4b whitelisted group": "#if " + WHITELIST[1] + "\n#error \"x\"\n#else\nhang();\n#endif\n",
        "#else in the keys whitelisted group": "#if " + WHITELIST[2] + "\n#error \"x\"\n#else\nhang();\n#endif\n",
        "keys whitelist is exact (TRANSPORT dropped)":
            "#if defined(AGRISYNC_KEYS_TEST) && !defined(BENCH_IMAGE)\nhang();\n#endif\n",
        "4b whitelist is exact (BENCH_CELL_HOST dropped)":
            "#if TRANSPORT == 2 && (defined(BENCH_FAULT_CTOR_ABORT)) && !defined(BENCH_IMAGE)\nhang();\n#endif\n",
        "LINK_HOST #else body is exact": link.replace("TRANSPORT_HOST\n#endif", "TRANSPORT_HOST\nhang();\n#endif"),
        "LINK_HOST #else, other guard": link.replace("defined(BENCH_FAULT_BAD_HOST)", "defined(BENCH_FAULT_BAD_CHUNK)"),
        "LINK_HOST #else, other define": link.replace("#define LINK_HOST TRANSPORT_HOST", "#define LINK_HOST CELL_X"),
        "LINK_HOST #elif": link.replace("#else", "#elif 1"),
        "derived name unguarded (BENCH_FAULT_NAME style)": "#if defined(BENCH_FAULT_A)\n#define HANG_MS 5\n#endif\n"
                                                          "sleep(HANG_MS);\n",
        "derived name in a negative guard": "#if defined(BENCH_FAULT_A)\n#define HANG_MS 5\n#endif\n"
                                            "#ifndef HANG_MS\nx();\n#endif\n",
        "derived of derived": "#if defined(BENCH_FAULT_A)\n#define D1 1\n#endif\n#if defined(D1)\n#define D2 2\n#endif\n"
                              "f(D2);\n",
        "whitelist is exact": "#if (defined(BENCH_FAULT_CTOR_ABORT) + defined(BENCH_FAULT_SETUP_HANG)) > 1\nhang();\n#endif\n",
        "whitelisted line does not guard": "#if " + WHITELIST[0] + "\nf(BENCH_FAULT_A);\n#endif\n",
        "plain #if": "#if X\nf(BENCH_FAULT_A);\n#endif\n",
        "after #endif": '#if defined(BENCH_FAULT_A)\n#endif\nf(BENCH_FAULT_A); // x\n',
        "BENCH_IMAGE unguarded": "puts(BENCH_IMAGE_BANNER);\n",
        "BENCH_CELL_HOST #ifndef": "#ifndef BENCH_CELL_HOST\nx();\n#endif\n",
        "unterminated": "#if defined(BENCH_FAULT_A)\n",
    }
    for what, bad in bads.items():
        assert violations(bad), "self-test missed: " + what
    # derived names cross files: a.h derives it, b.cpp uses it unguarded
    assert check_sources({"a.h": "#if defined(BENCH_IMAGE)\n#define BANNER_X 1\n#endif\n", "b.cpp": "f(BANNER_X);\n"})[0]
    # M16: a bench macro in a nested source directory is found
    import tempfile
    with tempfile.TemporaryDirectory() as t:
        os.makedirs(os.path.join(t, "src", "sub"))
        with open(os.path.join(t, "src", "sub", "x.cpp"), "w") as f:
            f.write("int x = BENCH_FAULT_A;\n")
        found = source_files(t)
        assert [os.path.relpath(p, t) for p in found] == [os.path.join("src", "sub", "x.cpp")], found
        assert violations(open(found[0]).read()), "M16"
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
    files = source_files(ROOT)
    texts = {}
    for path in files:
        with open(path, encoding="utf-8") as f:
            texts[os.path.relpath(path, ROOT)] = f.read()
    bad, derived = check_sources(texts)
    errs += bad
    errs += missing_errors(texts[os.path.join("src", "main.cpp")])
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
          "bench group but the LINK_HOST one; derived bench names %s; field envs define none" % (len(files), ", ".join(sorted(derived)) or "none"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
