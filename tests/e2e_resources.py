#!/usr/bin/env python3
"""Process/FD-level checks of the running program, observed through /proc:

  * the tree is main -> 3 stages -> workers (workers have no children),
  * un-reaped workers of Stage 3 (zombies included) never exceed C and really
    run in parallel when C > 1,
  * every process keeps only the descriptors it needs (FD table of DESIGN.md);
    the SMALLEST count seen per role is the steady state (a process that was
    just forked briefly shows its parent's table before it closes the extras);
    for workers the smallest count >= 3 is used,
  * exactly ONE worker is forked per complete window (counted via the kernel's
    PID counter, when readable).
"""
import collections
import os
import random
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "os_project2")
failures = checks = 0


def check(cond, msg):
    global failures, checks
    checks += 1
    if not cond:
        failures += 1
        print("FAIL:", msg)


def proc_table():
    """pid -> ppid for every process (zombies included)."""
    t = {}
    for name in os.listdir("/proc"):
        if not name.isdigit():
            continue
        try:
            with open("/proc/%s/stat" % name) as fh:
                s = fh.read()
            t[int(name)] = int(s[s.rfind(")") + 2:].split()[1])
        except (OSError, ValueError, IndexError):
            pass
    return t


def nfds(pid):
    try:
        n = len(os.listdir("/proc/%d/fd" % pid))
    except OSError:
        return None  # exited
    return n or None  # a zombie has an empty fd directory


def last_pid():
    try:
        with open("/proc/sys/kernel/ns_last_pid") as fh:
            return int(fh.read())
    except OSError:
        return None


def make_input(path, rows, n, seed=1):
    rng = random.Random(seed)
    with open(path, "w") as fh:
        for _ in range(rows):
            fh.write(" ".join("%.4f" % rng.uniform(-100, 100) for _ in range(n)) + "\n")


def observe(args, cwd):
    p = subprocess.Popen([BIN] + args, cwd=cwd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    obs = {"max_workers": 0, "stages_seen": set(), "deep": False,
           "fd_main": 10**9, "fd_s1": 10**9, "fd_s2": 10**9, "fd_s3": 10**9, "fd_worker": 10**9, "worker_counts": collections.Counter()}
    start_pid = last_pid()
    while p.poll() is None:
        t = proc_table()
        kids = {}
        for pid, ppid in t.items():
            kids.setdefault(ppid, []).append(pid)
        stages = sorted(kids.get(p.pid, []))
        obs["stages_seen"].add(len(stages))
        f = nfds(p.pid)
        if f is not None: obs["fd_main"] = min(obs["fd_main"], f)
        for idx, s in enumerate(stages[:3]):
            ws = kids.get(s, [])
            if idx == 2:
                obs["max_workers"] = max(obs["max_workers"], len(ws))
            f = nfds(s)
            if f is not None: obs["fd_s%d" % (idx + 1)] = min(obs["fd_s%d" % (idx + 1)], f)
            for w in ws:
                if kids.get(w):
                    obs["deep"] = True
                f = nfds(w)
                if f is not None: obs["worker_counts"][f] += 1
    p.communicate()
    wc = obs["worker_counts"]
    live = [n for n in wc if n >= 3]                           # < 3 = process already tearing down
    obs["fd_worker"] = min(live) if live else 0                # steady state (a fresh fork shows its parent's table first)
    end_pid = last_pid()
    obs["rc"] = p.returncode
    obs["forks"] = (end_pid - start_pid) if (start_pid is not None and end_pid is not None and end_pid >= start_pid) else None
    return obs


def main():
    if not os.path.exists(BIN):
        print("binary not found; run `make` first")
        return 2
    tmp = tempfile.mkdtemp(prefix="os2res")
    inp = os.path.join(tmp, "in.txt")
    W, ROWS, N = 4, 2, 8003              # 2000 windows per row, 3 samples dropped per row
    K = ROWS * (N // W)
    make_input(inp, ROWS, N)
    for C in (1, 2, 3, 4):
        label = "C=%d" % C
        best = 0
        for attempt in range(3 if C >= 2 else 1):   # sampling through /proc is timing dependent: retry
            o = observe([inp, str(W), str(C)], tmp)
            best = max(best, o["max_workers"])
            check(o["rc"] == 0, label + ": exit code %r" % o["rc"])
            check(o["stages_seen"] <= {0, 1, 2, 3}, label + ": more than 3 direct children of main: %r" % o["stages_seen"])
            check(not o["deep"], label + ": a worker has children")
            check(o["max_workers"] <= C, label + ": %d un-reaped workers > C" % o["max_workers"])   # hard limit, every sample
            # FD table: 3 standard descriptors + only what the process needs
            check(o["fd_main"] <= 3 + 3, label + ": main keeps %d fds" % o["fd_main"])      # path.w, results.r, temp file
            check(o["fd_s1"] <= 3 + 2 + 1, label + ": stage1 keeps %d fds" % o["fd_s1"])    # + the input file
            check(o["fd_s2"] <= 3 + 2, label + ": stage2 keeps %d fds" % o["fd_s2"])
            check(o["fd_s3"] <= 3 + 2, label + ": stage3 at rest keeps %d fds" % o["fd_s3"])
            check(o["fd_worker"] <= 3 + 1, label + ": a worker keeps %d fds" % o["fd_worker"])
            if best >= 2 or C == 1:
                break
        if C >= 2:
            check(best >= 2, label + ": workers never ran in parallel (max %d)" % best)
        print("  %s: max un-reaped workers=%d, fds main/s1/s2/s3/worker=%d/%d/%d/%d/%d"
              % (label, best, o["fd_main"], o["fd_s1"], o["fd_s2"], o["fd_s3"], o["fd_worker"]))
    # one worker per complete window: PIDs consumed = 3 stages + K workers.  Exact when the machine is quiet;
    # unrelated processes may add a few, but "two workers per window" or "missing workers" would be far off.
    deltas = []
    for attempt in range(3):
        o = observe([inp, str(W), "4"], tmp)
        if o["forks"] is not None:
            deltas.append(o["forks"])
            if o["forks"] == 3 + K:
                break
    if deltas:
        check(min(deltas) >= 3 + K, "fewer processes than 3 stages + %d workers were forked: %r" % (K, deltas))
        check(min(deltas) <= 3 + K + 20, "more than one worker per window? forked %r, expected about %d" % (deltas, 3 + K))
        print("  forked processes per run: %r (exact expectation %d)" % (deltas, 3 + K))
    else:
        print("  (kernel PID counter unusable: fork count skipped)")
    print("e2e_resources: %d checks, %d failed" % (checks, failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
