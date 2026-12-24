#!/usr/bin/env python3
"""Time the compiler backend, and summarise one build against another.

  tools/perf/backend_bench.py OLD NEW            # compare two builds
  tools/perf/backend_bench.py NEW                # time one build
  tools/perf/backend_bench.py OLD NEW --set standard --runs 5
  tools/perf/backend_bench.py OLD NEW path/to/program.k --markdown

OLD and NEW are each a build directory, or a directory holding the `kanagawa`
executable and its backend library. A directory with only the backend library
also works if --compiler names a kgrust `kanagawa`, which loads the backend
from KG_BACKEND_DIR.

Each program is compiled --runs times by each build, taking turns, and the
medians are reported: seconds for the whole compile (frontend included), CPU
seconds and peak memory, then the backend stages that take the most time. The
files the two builds write are compared as well, because a speed-up that
changes the output is a different result.

Program sets (default quick):
  quick      cache, bits, string: about a minute against upstream's backend
  standard   quick, and array and float: about three minutes
  heavy      risc-v alone: minutes per run and several GB with upstream's backend

Use a quiet machine: other work moves every number here. Exits 1 if a compile
fails or the outputs differ. Needs only Python 3.8 on macOS, Linux or Windows.
"""
import argparse
import hashlib
import json
import math
import os
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TESTS = ROOT / "test" / "library"
QUICK = ["data/cache.k", "data/bits.k", "data/string.k"]
SETS = {
    "quick": QUICK,
    "standard": QUICK + ["data/array.k", "numeric/float.k"],
    "heavy": ["processor/risc-v.k"],
}
# As test/library/CMakeLists.txt defines its one-hart test.
PROGRAM_OPTIONS = {"processor/risc-v.k": ["--define=mask#0x1FFF"]}
EXE = "kanagawa.exe" if os.name == "nt" else "kanagawa"
LIBRARY = "kanagawa-backend.dll" if os.name == "nt" else "libkanagawa-backend.*"
TIMING_ROW = re.compile(r"^([^,]+),([0-9.eE+-]+)$")
# A list of source locations. Its order varies between runs of one build.
LOCATIONS = re.compile(rb"//\s*\{.*$", re.M)


class Build:
    def __init__(self, label, where, compiler):
        self.label = label
        path = Path(where).expanduser().resolve()
        dirs = [path, path / "dist" / "bin", path / "bin"]
        self.env = {k: v for k, v in os.environ.items()
                    if k not in ("KG_BACKEND_DIR", "KG_BACKEND_CACHE", "KG_BACKEND_CACHE_FILES")}
        if compiler:
            lib = next((d for d in dirs if any(d.glob(LIBRARY))), None)
            if not lib:
                sys.exit(f"backend_bench: no {LIBRARY} in {path}")
            self.exe, self.path = Path(compiler).expanduser().resolve(), lib
            self.env["KG_BACKEND_DIR"] = str(lib)
        else:
            exe = next((d / EXE for d in dirs if (d / EXE).is_file()), None)
            if not exe:
                sys.exit(f"backend_bench: no kanagawa executable in {path} (a library alone needs --compiler)")
            self.exe, self.path = exe, exe.parent
        if not os.access(self.exe, os.X_OK):
            sys.exit(f"backend_bench: {self.exe} is not an executable")


def stages_of(text):
    """The table `-v` prints after "Compilation times:", as {stage: seconds}."""
    stages = {}
    lines = iter(text.splitlines())
    for line in lines:
        if line.endswith("Compilation times:"):
            next(lines, None)  # the header
            for row in lines:
                m = TIMING_ROW.match(row)
                if not m:
                    break
                stages[m[1]] = stages.get(m[1], 0.0) + float(m[2])
    return stages


def outputs_of(directory):
    """{file: (hash, hash without source-location lists)}"""
    found = {}
    for p in sorted(directory.rglob("*")):
        if p.is_file():
            data = p.read_bytes()
            code = LOCATIONS.sub(b"", data) if p.suffix in (".sv", ".v") else data
            found[str(p.relative_to(directory))] = (hashlib.sha256(data).hexdigest(), hashlib.sha256(code).hexdigest())
    return found


def measure(argv, **popen):
    """Run a command: its exit code, and the CPU seconds and peak memory in MB of it and its children."""
    if os.name == "nt":
        return measure_windows(argv, **popen)
    process = subprocess.Popen(argv, **popen)
    try:
        _, status, usage = os.wait4(process.pid, 0)
    except BaseException:
        process.kill()
        process.wait()
        raise
    process.returncode = -os.WTERMSIG(status) if os.WIFSIGNALED(status) else os.WEXITSTATUS(status)
    return process.returncode, usage.ru_utime + usage.ru_stime, usage.ru_maxrss / (1 << 20 if sys.platform == "darwin" else 1 << 10)


def measure_windows(argv, **popen):
    """As `wait4` counts it, through a job object: a process's own counters leave out its children, and kgrust's
    `kanagawa` runs the backend in one. The memory is the largest process's peak commit, not its resident set."""
    import ctypes
    from ctypes import wintypes

    class Accounting(ctypes.Structure):  # JOBOBJECT_BASIC_ACCOUNTING_INFORMATION
        _fields_ = [(n, ctypes.c_int64) for n in ("user", "kernel", "period_user", "period_kernel")] + [
            (n, wintypes.DWORD) for n in ("faults", "processes", "active", "terminated")]

    class Limits(ctypes.Structure):  # JOBOBJECT_EXTENDED_LIMIT_INFORMATION
        _fields_ = [("process_time", ctypes.c_int64), ("job_time", ctypes.c_int64), ("flags", wintypes.DWORD),
                    ("min_working_set", ctypes.c_size_t), ("max_working_set", ctypes.c_size_t), ("active", wintypes.DWORD),
                    ("affinity", ctypes.c_size_t), ("priority", wintypes.DWORD), ("scheduling", wintypes.DWORD),
                    ("io", ctypes.c_uint64 * 6), ("process_limit", ctypes.c_size_t), ("job_limit", ctypes.c_size_t),
                    ("peak_process", ctypes.c_size_t), ("peak_job", ctypes.c_size_t)]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateJobObjectW.restype = wintypes.HANDLE

    def check(ok):
        if not ok:
            raise ctypes.WinError(ctypes.get_last_error())
        return ok

    job = wintypes.HANDLE(check(kernel32.CreateJobObjectW(None, None)))
    try:
        process = subprocess.Popen(argv, **popen)
        try:
            # Children started from here on belong to the job too: well before the frontend is done.
            check(kernel32.AssignProcessToJobObject(job, wintypes.HANDLE(int(process._handle))))
            process.wait()
        except BaseException:
            process.kill()
            process.wait()
            raise
        used, limits = Accounting(), Limits()
        check(kernel32.QueryInformationJobObject(job, 1, ctypes.byref(used), ctypes.sizeof(used), None))
        check(kernel32.QueryInformationJobObject(job, 9, ctypes.byref(limits), ctypes.sizeof(limits), None))
        return process.returncode, (used.user + used.kernel) * 1e-7, limits.peak_process / (1 << 20)
    finally:
        kernel32.CloseHandle(job)


def compile_once(build, source, options, want_outputs):
    work = Path(tempfile.mkdtemp(prefix="backend-bench-"))
    try:
        out = work / "out"
        out.mkdir()
        argv = [str(build.exe), "compile", "-v", "--backend=sv", "--optimize=2",
                f"--import-dir={ROOT / 'library'}", f"--base-library={ROOT / 'library' / 'base.k'}",
                "-o", "test", *options, str(source)]
        with open(work / "log", "w+b") as log:
            start = time.perf_counter()
            code, cpu, mb = measure(argv, cwd=out, env=build.env, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
            wall = time.perf_counter() - start
            log.seek(0)
            text = log.read().decode(errors="replace")
        if code:
            tail = "\n".join(text.splitlines()[-15:])
            sys.exit(f"backend_bench: {build.label} failed on {source} (exit {code})\n"
                     f"  {shlex.join(argv)}\n{tail}")
        return {
            "wall": wall,
            "cpu": cpu,
            "mb": mb,
            "stages": stages_of(text),
            "outputs": outputs_of(out) if want_outputs else None,
        }
    finally:
        shutil.rmtree(work, ignore_errors=True)


def compare_outputs(old, new):
    if old == new:
        return "same", []
    differ = [f for f in sorted(set(old) | set(new)) if f not in old or f not in new or old[f][1] != new[f][1]]
    return ("DIFFERENT", differ) if differ else ("same*", [])


def median_run(runs):
    names = {n for r in runs for n in r["stages"]}
    result = {k: statistics.median(r[k] for r in runs) for k in ("wall", "cpu", "mb")}
    result["wall_min"], result["wall_max"] = min(r["wall"] for r in runs), max(r["wall"] for r in runs)
    result["stages"] = {n: statistics.median(r["stages"].get(n, 0.0) for r in runs) for n in names}
    return result


def ratio(old, new):
    if max(old, new) < 0.001:
        return "-"
    return f"{old / new:.1f}x" if old < 1000 * new else ">1000x"


def show(rows, markdown):
    """Rows of strings, the first the header; the first column is text."""
    if markdown:
        for i, row in enumerate(rows):
            print("| " + " | ".join(row) + " |")
            if i == 0:
                print("|" + "|".join(["---"] + ["---:"] * (len(row) - 1)) + "|")
        return
    widths = [max(len(r[i]) for r in rows) for i in range(len(rows[0]))]
    for i, row in enumerate(rows):
        print("  ".join(c.ljust(w) if j == 0 else c.rjust(w) for j, (c, w) in enumerate(zip(row, widths))))
        if i == 0:
            print("  ".join("-" * w for w in widths))


def summarise(builds, results, top, markdown):
    two = len(builds) == 2
    labels = [b.label for b in builds]
    print()
    if two:
        rows = [["Program", "Old", "New", "Speedup", "CPU old", "CPU new", "MB old", "MB new", "Output"]]
        for r in results:
            o, n = (r["builds"][l] for l in labels)
            rows.append([r["program"], f"{o['wall']:.2f} s", f"{n['wall']:.2f} s", ratio(o["wall"], n["wall"]),
                         f"{o['cpu']:.2f} s", f"{n['cpu']:.2f} s", f"{o['mb']:.0f}", f"{n['mb']:.0f}", r["output"]])
    else:
        rows = [["Program", "Time", "CPU", "MB"]]
        for r in results:
            n = r["builds"][labels[0]]
            rows.append([r["program"], f"{n['wall']:.2f} s", f"{n['cpu']:.2f} s", f"{n['mb']:.0f}"])
    show(rows, markdown)

    # "(inclusive)" timers contain others, so they are left out of the ranking.
    totals = [{} for _ in builds]
    for r in results:
        for total, label in zip(totals, labels):
            for name, seconds in r["builds"][label]["stages"].items():
                if "(inclusive)" not in name:
                    total[name] = total.get(name, 0.0) + seconds
    ranked = sorted({n for t in totals for n in t}, key=lambda n: -max(t.get(n, 0.0) for t in totals))[:top]
    if ranked:
        print("\nLargest backend stages, all programs together:\n")
        rows = [["Stage", "Old", "New", "Speedup"] if two else ["Stage", "Time"]]
        for name in ranked:
            seconds = [t.get(name, 0.0) for t in totals]
            rows.append([name] + [f"{s:.3f} s" for s in seconds] + ([ratio(*seconds)] if two else []))
        show(rows, markdown)

    print()
    if two:
        walls = [sum(r["builds"][l]["wall"] for r in results) for l in labels]
        mean = math.exp(statistics.mean(math.log(r["builds"][labels[0]]["wall"] / r["builds"][labels[1]]["wall"])
                                        for r in results))
        print(f"Overall: {walls[0]:.2f} s -> {walls[1]:.2f} s; {mean:.2f}x speedup (geometric mean; below 1 is slower).")
        if any(r["output"] == "same*" for r in results):
            print("same*: identical but for source locations listed in comments, whose order varies between runs.")
        for r in results:
            if r["differ"]:
                print(f"OUTPUT DIFFERS for {r['program']}: {', '.join(r['differ'])}")
    spread = max((b["wall_max"] - b["wall_min"]) / b["wall"] for r in results for b in r["builds"].values())
    if spread > 0.15:
        print(f"Runs of the same compile varied by up to {spread:.0%}: the machine may be busy; try more --runs.")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("paths", nargs="+", metavar="OLD NEW [PROGRAM.k ...]", help="one or two builds, then any programs to use instead of a set")
    ap.add_argument("--set", choices=SETS, default="quick", help="which programs to compile (default quick)")
    ap.add_argument("--runs", type=int, default=3, help="compiles per program and build (default 3)")
    ap.add_argument("--top", type=int, default=8, help="how many backend stages to list (default 8)")
    ap.add_argument("--compiler", metavar="EXE", help="a kgrust `kanagawa` to load both backend libraries into")
    ap.add_argument("--option", action="append", default=[], metavar="OPT", help="an extra compiler option, as --option=--mem-to-array")
    ap.add_argument("--markdown", action="store_true", help="print Markdown tables, for a pull request")
    ap.add_argument("--json", metavar="FILE", help="also write the medians to FILE")
    args = ap.parse_intermixed_args()
    if args.runs < 1:
        ap.error("--runs must be at least 1")
    where = [p for p in args.paths if not p.endswith(".k")]
    if len(where) not in (1, 2):
        ap.error("give one or two builds")
    builds = [Build(l, w, args.compiler) for l, w in zip(["old", "new"] if len(where) == 2 else ["new"], where)]

    given = [p for p in args.paths if p.endswith(".k")]
    programs = [(p, Path(p).resolve()) for p in given] or [(p, TESTS / p) for p in SETS[args.set]]
    for _, source in programs:
        if not source.is_file():
            sys.exit(f"backend_bench: {source} not found")

    for b in builds:
        print(f"{b.label}: {b.path}")
    results = []
    for name, source in programs:
        runs = {b.label: [] for b in builds}
        for i in range(args.runs):
            # Alternate who goes first, so that neither always runs on a warmer machine.
            for b in builds if i % 2 == 0 else builds[::-1]:
                print(f"{name}: run {i + 1}/{args.runs}, {b.label} ...", file=sys.stderr, flush=True)
                runs[b.label].append(compile_once(b, source, PROGRAM_OPTIONS.get(name, []) + args.option,
                                                  want_outputs=i == 0 and len(builds) == 2))
        output, differ = compare_outputs(*(runs[b.label][0]["outputs"] for b in builds)) if len(builds) == 2 else (None, [])
        results.append({"program": name, "output": output, "differ": differ,
                        "builds": {label: median_run(r) for label, r in runs.items()}})
    summarise(builds, results, args.top, args.markdown)
    if args.json:
        Path(args.json).write_text(json.dumps({"builds": {b.label: str(b.path) for b in builds}, "runs": args.runs,
                                               "programs": results}, indent=2) + "\n")
    return 1 if any(r["differ"] for r in results) else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
