#!/usr/bin/env python3
"""Soak test: plays through the menus and into the first level with scripted
input (ND_AUTOPRESS), then checks neverdead.log for crashes, hangs and new stubs.

    python tools/soak_test.py                 # one run, about 6 minutes
    python tools/soak_test.py --runs 3        # three runs back to back
    python tools/soak_test.py --script "START,WAIT:5,A,EXIT"
    python tools/soak_test.py --record        # play it yourself once; later runs replay you

--record starts the game with an empty save folder and records your controller,
keyboard and mouse until you quit (hold Back in the pause menu, or close the
window). From then on each run replays that recording (soak/recording.txt)
instead of the built-in script; --script or --no-replay go back to the script.

Run it before tagging a release. Each run uses a fresh save folder (so the game
always starts with no saves and goes New Game -> first level), keeps its log in
soak/run-N.log and prints PASS or FAIL with the reason. Your own saves and
settings aren't touched (neverdead.ini is read but the in-game settings aren't changed).

Exit code 0 when every run passed.
"""
import argparse
import datetime
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Title screen -> New Game -> difficulty -> first level, then a bit of play:
# moving, looking, shooting, jumping, aiming, pausing. The waits are generous
# (loading and the opening cutscene); A also skips cutscenes.
DEFAULT_SCRIPT = ",".join([
    "A", "A", "A", "WAIT:1",                      # skip the intro videos
    "START", "WAIT:1", "A", "WAIT:1",             # title screen, then the first prompt
    "DOWN", "DOWN", "A",                          # no saves: continue without saving
    "UP", "A", "WAIT:1", "A",                     # main menu: New Game, difficulty
    "WAIT:4", "A", "WAIT:4",                      # loading; A skips the opening cutscene
    "A", "A", "A", "A", "WAIT:6", "A", "A", "B",  # (as recorded on a real run)
    "WAIT:6", "A", "A", "WAIT:12", "A", "WAIT:6", "A", "WAIT:4", "A", "A",
    "WAIT:5",
    # Play: about two minutes of moving, turning, shooting and jumping.
    *(["MOVE:UP:4", "LOOK:LEFT:1", "HOLD:RT:2", "A", "MOVE:LEFT:2", "HOLD:LT:1.5", "HOLD:RT:2",
       "MOVE:UP:3", "LOOK:RIGHT:1.5", "A", "MOVE:RIGHT:2", "X", "MOVE:DOWN:2"] * 4),
    "START", "WAIT:4", "DOWN", "UP", "START", "WAIT:5",   # pause menu and back
    "EXIT",
])


def script_seconds(script):
    total = 0.0
    for tok in script.split(","):
        part = tok.strip().upper().split(":")
        if part[0] == "EXIT" or not part[0]:
            continue
        if part[0] == "WAIT" and len(part) == 2:
            total += float(part[1])
        elif part[0] in ("HOLD", "MOVE", "LOOK") and len(part) == 3:
            total += float(part[2])
        else:
            total += 2.0
    return total


def find_exe():
    for path in ("build/runtime/NeverDeadRecomp.exe", "build/windows/runtime/NeverDeadRecomp.exe", "build/runtime/NeverDeadRecomp"):
        full = os.path.join(REPO, path)
        if os.path.exists(full):
            return full
    return None


def analyse(log_text):
    """What a run's log says: crash lines, stubs, frame rates, how far the script got."""
    result = {
        "fatal": [l for l in log_text.splitlines() if " FATAL:" in l],
        "finished": "Autopress: script finished" in log_text or "Quit to desktop" in log_text,
        "stubs": sorted(set(re.findall(r"STUB (\w+)\(", log_text))),
        "fps": [float(m) for m in re.findall(r"Performance: (\d+) fps average", log_text)],
        "worst_ms": [float(m) for m in re.findall(r"slowest frame ([\d.]+) ms", log_text)],
        "frames": 0,
        "step": None,
    }
    frames = re.findall(r"VdSwap: frame (\d+)", log_text)
    if frames:
        result["frames"] = int(frames[-1])
    steps = re.findall(r"Autopress: step (\d+) of (\d+)", log_text)
    if steps:
        result["step"] = steps[-1]
    return result


def recording_seconds(path):
    last = 0.0
    with open(path) as f:
        for line in f:
            if line.strip() and not line.startswith("#"):
                last = float(line.split()[0])
    return last


def record(exe, out_dir, keep_saves):
    path = os.path.join(out_dir, "recording.txt")
    log_path = os.path.join(out_dir, "record.log")
    hdd = None
    args = [exe, "--log", log_path]
    if not keep_saves:
        hdd = tempfile.mkdtemp(prefix="nd-soak-hdd-")
        args += ["--hdd", hdd]
    env = dict(os.environ)
    env.update({"ND_RECORD_INPUT": path, "ND_NO_DIALOGS": "1", "ND_NO_SKIP_INTRO": "1"})
    print("Recording: play from the start (no saves) into the level, then quit -\n"
          "hold Back / Backspace in the pause menu, or close the window.", flush=True)
    try:
        subprocess.call(args, cwd=os.path.dirname(exe), env=env)
    finally:
        if hdd:
            shutil.rmtree(hdd, ignore_errors=True)
    if not os.path.exists(path):
        sys.exit("No recording was written - see " + log_path)
    changes = sum(1 for l in open(path) if l.strip() and not l.startswith("#"))
    print(f"Recorded {changes} input changes over {recording_seconds(path) / 60:.1f} minutes to {path}.\n"
          "Run python tools/soak_test.py to replay it.")


def run_once(exe, inputs, limit, index, out_dir, hang_seconds, keep_saves):
    log_path = os.path.join(out_dir, f"run-{index}.log")
    if os.path.exists(log_path):
        os.remove(log_path)
    hdd = None
    args = [exe, "--log", log_path]
    if not keep_saves:
        hdd = tempfile.mkdtemp(prefix="nd-soak-hdd-")
        args += ["--hdd", hdd]
    env = dict(os.environ)
    env.update(inputs)
    env["ND_NO_DIALOGS"] = "1"
    env["ND_NO_SKIP_INTRO"] = "1"   # the script and recordings expect the startup movies
    print(f"== Run {index}: up to {limit / 60:.1f} minutes", flush=True)

    start = time.time()
    proc = subprocess.Popen(args, cwd=os.path.dirname(exe), env=env)
    last_size, last_change, verdict = -1, time.time(), None
    try:
        while proc.poll() is None:
            time.sleep(2)
            now = time.time()
            size = os.path.getsize(log_path) if os.path.exists(log_path) else 0
            if size != last_size:
                last_size, last_change = size, now
            elif now - last_change > hang_seconds:
                verdict = f"hang: neverdead.log stopped growing for {hang_seconds} s"
                break
            if now - start > limit:
                verdict = f"timeout: the script didn't finish within {limit:.0f} s"
                break
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        if hdd:
            shutil.rmtree(hdd, ignore_errors=True)
    elapsed = time.time() - start

    text = ""
    if os.path.exists(log_path):
        with open(log_path, encoding="utf-8", errors="replace") as f:
            text = f.read()
    a = analyse(text)
    if a["fatal"]:
        verdict = "crash: " + a["fatal"][0].split(" FATAL:", 1)[1].strip()
    elif verdict is None and not a["finished"]:
        verdict = f"exited early (exit code {proc.returncode})"
    elif verdict is None and proc.returncode not in (0, None):
        verdict = f"exit code {proc.returncode}"

    print(f"   {'PASS' if verdict is None else 'FAIL - ' + verdict}  ({elapsed / 60:.1f} min, {a['frames']} frames)")
    if a["step"]:
        print(f"   script reached step {a['step'][0]} of {a['step'][1]}")
    if a["fps"]:
        print(f"   FPS: {min(a['fps']):.0f} lowest / {sum(a['fps']) / len(a['fps']):.0f} average over "
              f"{len(a['fps'])} samples; slowest frame {max(a['worst_ms']):.1f} ms")
    for line in a["fatal"][:6]:
        print("   " + line.strip())
    print(f"   log: {log_path}")
    return verdict, a


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", help="NeverDeadRecomp.exe to test (default: the one in build/)")
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--script", default=DEFAULT_SCRIPT, help="ND_AUTOPRESS steps (see runtime/src/input.cpp)")
    ap.add_argument("--delay", type=float, default=15, help="seconds before the script starts (intro videos)")
    ap.add_argument("--hang", type=float, default=90, help="seconds without log output that count as a hang")
    ap.add_argument("--keep-saves", action="store_true", help="use the normal save folder instead of an empty one")
    ap.add_argument("--record", action="store_true", help="record your own play-through for later runs to replay")
    ap.add_argument("--no-replay", action="store_true", help="use the script even if there's a recording")
    args = ap.parse_args()
    script_given = any(a == "--script" or a.startswith("--script=") for a in sys.argv[1:])

    exe = os.path.abspath(args.exe) if args.exe else find_exe()
    if not exe or not os.path.exists(exe):
        sys.exit("No NeverDeadRecomp.exe found - build first (python tools/build.py) or pass --exe.")
    out_dir = os.path.join(REPO, "soak")
    os.makedirs(out_dir, exist_ok=True)
    if args.record:
        record(exe, out_dir, args.keep_saves)
        return 0

    recording = os.path.join(out_dir, "recording.txt")
    if os.path.exists(recording) and not script_given and not args.no_replay:
        seconds = recording_seconds(recording)
        inputs = {"ND_REPLAY": recording}
        limit = seconds + 10 + 120
        print(f"Soak test of {exe}\nreplaying {recording} ({seconds / 60:.1f} minutes)")
    else:
        script = args.script if "EXIT" in args.script.upper() else args.script + ",EXIT"
        inputs = {"ND_AUTOPRESS": script, "ND_AUTOPRESS_DELAY": str(args.delay)}
        limit = args.delay + script_seconds(script) + 120
        print(f"Soak test of {exe}\n{len(script.split(','))} steps, about {script_seconds(script) / 60:.1f} minutes "
              f"of input after {args.delay:.0f} s")

    failures, stubs = 0, set()
    for i in range(1, args.runs + 1):
        verdict, a = run_once(exe, inputs, limit, i, out_dir, args.hang, args.keep_saves)
        failures += verdict is not None
        stubs.update(a["stubs"])

    report = os.path.join(out_dir, "report.txt")
    with open(report, "w") as f:
        f.write(f"Soak test {datetime.datetime.now():%Y-%m-%d %H:%M}: {args.runs - failures} of {args.runs} passed\n")
        f.write("Unimplemented functions the game called: " + (", ".join(sorted(stubs)) or "none") + "\n")
    print(f"\n{args.runs - failures} of {args.runs} runs passed.")
    if stubs:
        print("Unimplemented functions the game called (worth a look if new): " + ", ".join(sorted(stubs)))
    print(f"Report: {report}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
