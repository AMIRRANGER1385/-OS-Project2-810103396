#!/usr/bin/env python3
"""End-to-end tests: ./os_project2 versus an independent Python reference.

* The reference re-implements the specification from scratch (no shared code).
* Numbers are compared with an absolute tolerance of 1e-6; record counts, order,
  number of values per CHUNK and the six-digit format must match exactly.
* Failure cases must exit non-zero, leave an existing output.txt untouched, leave
  no temporary file behind, and must not leave orphan/zombie child processes.
* Every run has a timeout, so a deadlock is reported as a failure.
"""
import ctypes
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "os_project2")
TIMEOUT = 60

TOKEN = re.compile(r"[+-]?([0-9]+(\.[0-9]*)?|\.[0-9]+)([eE][+-]?[0-9]+)?\Z")
FORMATTED = re.compile(r"-?[0-9]+\.[0-9]{6}\Z")

# ---- make this process a "subreaper": orphaned grandchildren come to US, so a
# ---- main() that forgets to waitpid() a stage becomes visible below.
try:
    ctypes.CDLL("libc.so.6", use_errno=True).prctl(36, 1, 0, 0, 0)  # PR_SET_CHILD_SUBREAPER
    SUBREAPER = True
except Exception:
    SUBREAPER = False

failures = 0
checks = 0


def check(cond, msg):
    global failures, checks
    checks += 1
    if not cond:
        failures += 1
        print("FAIL:", msg)


# ------------------------------------------------------------------ reference
def ref_process(lines, W):
    """Returns the expected output.txt as a list of (seq, [chunks]) or raises ValueError."""
    rows = []
    for line in lines:
        toks = line.replace("\t", " ").split(" ")
        toks = [t for t in toks if t != ""]
        if not toks:
            continue
        if len(toks) > 100000:
            raise ValueError("too long")
        x = []
        for t in toks:
            if not TOKEN.match(t):
                raise ValueError("bad token " + t)
            v = float(t)
            if abs(v) > 1e100 or v != v:
                raise ValueError("range")
            x.append(v)
        n = len(x)
        out = [0] * n
        if n >= 50:
            s = sorted(x)
            lo, up = (n - 1) // 50, (49 * (n - 1) + 49) // 50
            L, U = s[lo], s[up]
            out = [1 if (v < L or v > U) else 0 for v in x]
        a, b = min(x), max(x)
        y = [0.0 if a == b else (v - a) / (b - a) for v in x]
        chunks = []
        for j in range(n // W):
            ys, ms = y[j * W:(j + 1) * W], out[j * W:(j + 1) * W]
            fixed = list(ys)
            for i in range(W):
                if ms[i]:
                    l = i - 1
                    while l >= 0 and ms[l]:
                        l -= 1
                    r = i + 1
                    while r < W and ms[r]:
                        r += 1
                    hl, hr = l >= 0, r < W
                    fixed[i] = (ys[l] + ys[r]) / 2 if hl and hr else ys[l] if hl else ys[r] if hr else 0.0
            chunks.append(fixed)
        rows.append(chunks)
    return rows


def compare(output_bytes, expected_rows, label):
    text = output_bytes.decode()
    check(text == "" or text.endswith("\n"), label + ": every record ends with a newline")
    lines = text.split("\n")[:-1] if text else []
    pos = 0
    for seq, chunks in enumerate(expected_rows):
        if pos >= len(lines) or lines[pos] != "ROW %d %d" % (seq, len(chunks)):
            check(False, label + ": ROW header mismatch at row %d (got %r)" % (seq, lines[pos] if pos < len(lines) else None))
            return
        pos += 1
        for j, ch in enumerate(chunks):
            if pos >= len(lines):
                check(False, label + ": missing CHUNK")
                return
            f = lines[pos].split(" ")
            pos += 1
            if f[0] != "CHUNK" or f[1] != str(j) or len(f) != 2 + len(ch):
                check(False, label + ": bad CHUNK header/size at row %d chunk %d" % (seq, j))
                return
            for got, want in zip(f[2:], ch):
                if not FORMATTED.match(got) or abs(float(got) - want) > 1e-6:
                    check(False, label + ": value mismatch row %d chunk %d: %s vs %.9f" % (seq, j, got, want))
                    return
    check(pos == len(lines), label + ": no extra records")


# ------------------------------------------------------------------ runner
def run(args, cwd, timeout=TIMEOUT):
    t0 = time.time()
    try:
        p = subprocess.run([BIN] + args, cwd=cwd, capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, b"", b"TIMEOUT", time.time() - t0
    return p.returncode, p.stdout, p.stderr, time.time() - t0


def no_orphans(label):
    """With the subreaper trick: any child still around means main did not reap a stage/worker."""
    if not SUBREAPER:
        return
    time.sleep(0.05)
    try:
        pid, _ = os.waitpid(-1, os.WNOHANG)
        check(False, label + ": a child process was left behind (zombie/orphan), pid %s" % pid)
        while True:  # clean up for the following tests
            try:
                if os.waitpid(-1, os.WNOHANG) == (0, 0):
                    break
            except ChildProcessError:
                break
    except ChildProcessError:
        pass


def leftovers(cwd):
    return [f for f in os.listdir(cwd) if f.startswith(".output.txt.")]


def rnd_token(rng):
    kind = rng.randrange(6)
    v = rng.uniform(-1000, 1000)
    if kind == 0: return repr(v)
    if kind == 1: return "%.3f" % v
    if kind == 2: return "%e" % v
    if kind == 3: return str(int(v))
    if kind == 4: return "%.2E" % (v * 1e-3)
    return "%+.4f" % v


def make_row(rng, n, spikes=True):
    toks = [rnd_token(rng) for _ in range(n)]
    if spikes and n >= 50:
        for _ in range(max(1, n // 20)):
            toks[rng.randrange(n)] = rng.choice(["1e6", "-1e6", "5e5", "-123456.5"])
    sep = lambda: rng.choice([" ", "  ", "\t", " \t "])
    return "".join(t + (sep() if i < n - 1 else "") for i, t in enumerate(toks))


def good_case(tmp, label, content, args, rows_expected=None):
    d = tempfile.mkdtemp(dir=tmp)
    inp = os.path.join(d, "input.txt")
    with open(inp, "w") as fh:
        fh.write(content)
    W = int(args[0]) if args else 44100
    rc, out, err, el = run([inp] + args, d)
    check(rc == 0, "%s: exit code %r, stderr=%r" % (label, rc, err[:200]))
    check(leftovers(d) == [], label + ": temporary file left behind")
    no_orphans(label)
    if rc == 0:
        with open(os.path.join(d, "output.txt"), "rb") as fh:
            got = fh.read()
        exp = rows_expected if rows_expected is not None else ref_process(content.split("\n"), W)
        compare(got, exp, label)
    return el


def bad_case(tmp, label, content, args, must_mention=None, input_is_dir=False, with_old_output=True):
    d = tempfile.mkdtemp(dir=tmp)
    inp = os.path.join(d, "input.txt")
    if input_is_dir:
        os.mkdir(inp)
    elif content is not None:
        with open(inp, "w") as fh:
            fh.write(content)
    old = b"OLD CONTENT MUST SURVIVE\n"
    if with_old_output:
        with open(os.path.join(d, "output.txt"), "wb") as fh:
            fh.write(old)
    rc, out, err, el = run([inp if content is not None or input_is_dir else os.path.join(d, "missing.txt")] + args, d)
    check(rc not in (0, None), "%s: expected non-zero exit, got %r" % (label, rc))
    check(len(err) > 0, label + ": nothing on stderr")
    check(out == b"", label + ": stdout must stay empty")
    check(leftovers(d) == [], label + ": temporary file left behind")
    if with_old_output:
        with open(os.path.join(d, "output.txt"), "rb") as fh:
            check(fh.read() == old, label + ": previous output.txt was modified")
    if must_mention:
        check(must_mention.encode() in err, "%s: stderr should mention %r, got %r" % (label, must_mention, err[:300]))
    no_orphans(label)


def main():
    if not os.path.exists(BIN):
        print("binary not found; run `make` first")
        return 2
    rng = random.Random(20260203)
    tmp = tempfile.mkdtemp(prefix="os2e2e")
    try:
        # ---- 1. the example of the project statement, byte for byte
        d = tempfile.mkdtemp(dir=tmp)
        with open(d + "/input.txt", "w") as fh:
            fh.write("1 2 3\n5 5 5 5 5 5 5 5\n")
        rc, _, _, _ = run([d + "/input.txt", "4", "2"], d)
        want = ("ROW 0 0\nROW 1 2\nCHUNK 0 0.000000 0.000000 0.000000 0.000000\n"
                "CHUNK 1 0.000000 0.000000 0.000000 0.000000\n")
        check(rc == 0 and open(d + "/output.txt").read() == want, "spec example differs")
        no_orphans("spec example")

        # ---- 2. valid / empty inputs
        good_case(tmp, "empty file", "", ["4", "2"], [])
        good_case(tmp, "blank lines only", "\n  \n\t\n", ["4"], [])
        good_case(tmp, "no trailing newline + blank lines", "1 2 3 4\n\n  \n5 6 7 8 9", ["4", "2"])
        good_case(tmp, "scientific/neg/decimal", "-0.5 1.2e-3 +3 .5 7. -1E2 1e100 -1e100\n", ["4", "3"])

        # ---- 3. outlier thresholds: n = 1, 49, 50, 51, 100 (small W so windows exist)
        for n in (1, 2, 49, 50, 51, 100, 101, 149):
            content = "\n".join(make_row(rng, n) for _ in range(2)) + "\n"
            good_case(tmp, "outlier n=%d" % n, content, ["7", "4"])

        # ---- 4. window boundaries: W-1, W, W+1, 2W, 2W+1 (small W) with every C
        for W in (2, 5, 16):
            for n in (W - 1, W, W + 1, 2 * W, 2 * W + 1, 5 * W + W // 2):
                if n < 1:
                    continue
                content = make_row(rng, n) + "\n"
                for C in (1, 2, 4):
                    good_case(tmp, "window W=%d n=%d C=%d" % (W, n, C), content, [str(W), str(C)])

        # ---- 5. repair cases: consecutive outliers, constant rows, extreme spikes
        spike_row = " ".join(["0"] * 24 + ["9e9"] * 3 + ["0"] * 23 + ["-9e9"] + ["0"] * 49)
        good_case(tmp, "consecutive outliers", spike_row + "\n", ["10", "4"])
        good_case(tmp, "constant rows", " ".join(["3.25"] * 60) + "\n" + " ".join(["0"] * 100) + "\n", ["10", "2"])
        two = " ".join(str(i) for i in range(100))
        good_case(tmp, "0..99 outliers are only 0 and 99", two + "\n", ["10", "4"])

        # ---- 6. many windows with the worker cap (W = 2)
        for C in (1, 3, 4):
            good_case(tmp, "many windows C=%d" % C, make_row(rng, 2001) + "\n" + make_row(rng, 600) + "\n", ["2", str(C)])

        # ---- 7. default W = 44100 (one real second): the large-message / deadlock cases
        for n in (44099, 44100, 44101, 88200, 100000):
            el = good_case(tmp, "default W n=%d" % n, make_row(rng, n) + "\n", [])
        el = good_case(tmp, "default W, all boundary rows in one file",
                       "\n".join(make_row(rng, n) for n in (1, 44099, 44100, 44101, 88200, 100000)) + "\n", [])
        good_case(tmp, "W only (C default)", make_row(rng, 100000) + "\n", ["10000"])
        print("  large default-W run took %.2fs" % el)

        # ---- 8. failures: bad data
        for tok in ("abc", "NaN", "Infinity", "inf", "10x", "x0", "1e", "--1", "1,5", "0x10", "1e101", "-1e101", "1e400", "1e-400", "."):
            bad_case(tmp, "bad token %r" % tok, "1 2 3\n\n4 %s 6\n" % tok, ["4", "2"], must_mention="line 3")
        bad_case(tmp, "row of 100001 numbers", "1 " * 100000 + "1\n", [], must_mention="line 1")
        bad_case(tmp, "bad row after good rows (no partial output)", "1 2 3 4\n" * 50 + "1 2 oops\n", ["4", "2"], must_mention="line 51")
        bad_case(tmp, "missing input file", None, ["4"], with_old_output=True)
        bad_case(tmp, "input is a directory", None, ["4"], input_is_dir=True)
        bad_case(tmp, "failure without previous output", "1 2 x\n", ["4"], with_old_output=False)

        # ---- 9. failures: command line
        d = tempfile.mkdtemp(dir=tmp)
        with open(d + "/input.txt", "w") as fh:
            fh.write("1 2 3 4\n")
        for label, args in (("no args", []), ("empty path", [""]), ("4 args", ["input.txt", "4", "2", "9"]),
                            ("W=1", ["input.txt", "1"]), ("W=44101", ["input.txt", "44101"]), ("W=0", ["input.txt", "0"]),
                            ("W=-4", ["input.txt", "-4"]), ("W=4.5", ["input.txt", "4.5"]), ("W=abc", ["input.txt", "abc"]),
                            ("W=1e3", ["input.txt", "1e3"]), ("C=0", ["input.txt", "4", "0"]), ("C=5", ["input.txt", "4", "5"]),
                            ("C=2.0", ["input.txt", "4", "2.0"]), ("C=-1", ["input.txt", "4", "-1"]), ("C=''", ["input.txt", "4", ""])):
            rc, out, err, _ = run(args, d)
            check(rc not in (0, None) and len(err) > 0 and out == b"", "args %s: rc=%r" % (label, rc))
            check(not os.path.exists(d + "/output.txt"), "args %s: output.txt must not be created" % label)
        no_orphans("cli errors")

        # ---- 10. the input path is relative to the cwd and the name is arbitrary
        d = tempfile.mkdtemp(dir=tmp)
        with open(d + "/weird name.dat", "w") as fh:
            fh.write("1 2 3 4 5 6 7 8\n")
        rc, _, err, _ = run(["weird name.dat", "4"], d)
        check(rc == 0 and os.path.exists(d + "/output.txt"), "relative path with space: %r" % err)
        no_orphans("relative path")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print("e2e: %d checks, %d failed%s" % (checks, failures, "" if SUBREAPER else " (no subreaper: orphan check skipped)"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
