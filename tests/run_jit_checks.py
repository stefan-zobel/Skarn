# run_jit_checks.py -- whole programs through the baseline translator, against the interpreter.
#
# Runs every program below interpreted (--no-jit), as the driver runs it by default, with --jit-eager and
# with --jit-stress, and demands
#   1. the same results: the benchmarks' checksums, the raytracer's pinned image CRC, the self-tests of
#      aes256. Timings are not compared;
#   2. that generated code really ran: --jit-report must count entries into it. Otherwise a translator that
#      quietly refuses every program would pass. With --no-jit it must count none, or the translator
#      would be compared with itself;
#   3. the two decisions the default makes: a short script is not translated at all, and in exitbench.skn the
#      loops not worth translating are found.
# Then it prints how much faster the default was, from interleaved rounds. That table decides nothing: a shared
# machine, a CI runner above all, is too noisy for a limit.
#
# Where the driver has no translator (anything but Windows x64 and macOS arm64) that is an error.
#
# Usage (repo root or anywhere; Python 3.9+):
#   python tests/run_jit_checks.py
#   python tests/run_jit_checks.py --exe build/skarnvm --rounds 5
#
# Exit code: 0 = everything agreed; 1 otherwise.

import argparse
import re
import statistics
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from skarn_testlib import add_driver_options, find_driver, green, red, repo_root, run_driver, say  # noqa: E402

KERNEL = re.compile(r"^(\S+)\s+checksum=(-?\d+) wall_ns=(\d+)$", re.M)
IMAGE = re.compile(r"image\s+crc32 (\d+) -- matches the pinned value")
WALL = re.compile(r"^\s*wall\s+(\d+) ms", re.M)
AES_DONE = re.compile(r"^AES-256 demo: all known-answer tests passed\.$", re.M)
ENTRIES = re.compile(r"\bentries=(\d+)")
REMOVED = re.compile(r"\bremoved=(\d+)")
TRANSLATED = re.compile(r"\btranslated=(\S+)")  # the same on every platform for the same program


def benchmark(out):
    """({name: checksum}, {name: nanoseconds}), or None if the output holds no kernel."""
    found = KERNEL.findall(out)
    return ({n: c for n, c, _ in found}, {n: int(t) for n, _, t in found}) if found else None


def raytracer(out):
    image, wall = IMAGE.search(out), WALL.search(out)
    return ({"image": image.group(1)}, {"raytracer": int(wall.group(1)) * 1000000}) if image and wall else None


def aes(out):
    return ({"selftest": "passed"}, {}) if AES_DONE.search(out) else None


# (program, arguments, what reads its output)
PROGRAMS = [
    ("demo/bench/jitbench.skn", [], benchmark),
    ("demo/bench/codecbench.skn", [], benchmark),
    ("demo/bench/mapbench.skn", [], benchmark),
    ("demo/bench/exitbench.skn", [], benchmark),
    ("demo/raytracer/main.skn", ["--preview", "--quiet"], raytracer),
    ("demo/aes256.skn", [], aes),
]
OFF, DEFAULT = "--no-jit", "default"  # DEFAULT passes no switch: what a user gets
SHORT = "let words = toVec(collect(split(\"a short script\", \" \")))\nprintln(len(words))\n"


def main():
    ap = argparse.ArgumentParser(description="Compare whole programs with and without the baseline translator.")
    add_driver_options(ap, timeout=600)
    ap.add_argument("--rounds", type=int, default=3, help="timed rounds of each pair (default %(default)s)")
    opts = ap.parse_args()
    exe = find_driver(opts.exe, opts.config)
    root = repo_root()

    failures = []
    translated = {}  # program -> instructions translated, as --jit-report prints it
    times = {}  # kernel -> {OFF: [ns], DEFAULT: [ns]}

    with tempfile.TemporaryDirectory() as scratch:  # the raytracer writes its picture here
        def run(program, args, read, mode):
            """The program's results, or None after reporting why there are none."""
            flags = ([] if mode == DEFAULT else [mode]) + ["--jit-report"]
            r = run_driver(exe, flags + [root / program] + args, cwd=scratch, timeout=opts.timeout)
            what = "{} ({})".format(program, mode)
            got = read(r.out) if r.code == 0 else None
            if got is None:
                failures.append(what)
                say(red("FAIL  {}: exit {}, no valid result".format(what, r.code)))
                say("\n".join((r.err.strip() or r.out.strip()).splitlines()[-12:]))
                return None
            entered = ENTRIES.search(r.err)
            if mode == OFF and (not entered or int(entered.group(1)) != 0):
                failures.append(what)
                say(red("FAIL  {}: generated code was entered, or there is no report".format(what)))
                return None
            if mode != OFF and (not entered or int(entered.group(1)) == 0):
                failures.append(what)
                say(red("FAIL  {}: generated code was never entered".format(what)))
                return None
            removed = REMOVED.search(r.err)
            if mode == DEFAULT and "exitbench" in program and (not removed or int(removed.group(1)) == 0):
                failures.append(what)
                say(red("FAIL  {}: no entry was taken back".format(what)))
                return None
            if mode == DEFAULT and TRANSLATED.search(r.err):
                translated[program] = TRANSLATED.search(r.err).group(1)
            return got

        probe = run_driver(exe, ["--jit", "--dump-names"], timeout=opts.timeout)
        if "is available on" in probe.err:
            say(red("FAIL  this driver has no translator: " + probe.err.strip().splitlines()[0]))
            return 1

        short = Path(scratch) / "short.skn"
        short.write_text(SHORT, encoding="utf-8")
        r = run_driver(exe, ["--jit", "--jit-report", short], timeout=opts.timeout)
        if r.code != 0 or r.out.strip() != "3" or "functions=0 " not in r.err:
            failures.append("short script")
            say(red("FAIL  a short script: exit {}, {!r}, {!r}".format(r.code, r.out, r.err)))
        else:
            say(green("PASS") + "  a short script is not translated")

        for program, args, read in PROGRAMS:
            want, ok = None, True
            for mode in [OFF, DEFAULT] * max(1, opts.rounds) + ["--jit-eager", "--jit-stress"]:
                got = run(program, args, read, mode)
                if got is None:
                    ok = False
                    break
                results, walls = got
                if want is None:
                    want = results
                if results != want:
                    failures.append("{} ({})".format(program, mode))
                    say(red("FAIL  {} ({}): {} instead of {}".format(program, mode, results, want)))
                    ok = False
                    break
                if mode in (OFF, DEFAULT):
                    for kernel, ns in walls.items():
                        times.setdefault(kernel, {OFF: [], DEFAULT: []})[mode].append(ns)
            if ok:
                say(green("PASS") + "  {}  (translated: {})".format(program, translated.get(program, "?")))

    say()
    say("{:<14} {:>10} {:>10} {:>8}   (medians of {} rounds, for information)".format(
        "kernel", "no-jit ms", "jit ms", "gain", max(1, opts.rounds)))
    for kernel, t in times.items():
        if t[OFF] and t[DEFAULT]:
            off, jit = statistics.median(t[OFF]) / 1e6, statistics.median(t[DEFAULT]) / 1e6
            say("{:<14} {:>10.1f} {:>10.1f} {:>7.2f}x".format(kernel, off, jit, off / jit if jit else 0.0))

    say()
    say("==== jit checks: {} program(s), {} failure(s) ====".format(len(PROGRAMS), len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
