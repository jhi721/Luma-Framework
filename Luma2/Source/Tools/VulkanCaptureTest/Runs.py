"""Does the runs of Run.cmd: NVIDIA's at once, AMD's one after another. AMD's driver took the whole PC down with many test apps at once on its gpu (2026-12-23).

Usage: Runs.py <luma_mcp.py> <run>=<check script>=<build folder>...
The check scripts give each kind of device an app folder of its own (make_run_folder in RunTools.py).
Each writes <run>.log. The first error a display driver logs ends all of them, and an AMD run that fails is the last AMD one.
Prints the logs, the drivers' errors and the result, which names the skipped parts, with those of LUMA_TEST_SKIPPED. Exit code: the failures.
"""
import os
import subprocess
import sys
import time

import DriverErrors
import RunTools

SOURCE = os.path.dirname(os.path.abspath(__file__))
CHECK_SECONDS = 1
QUIT_SECONDS = 60  # A check can be in a call that has to time out first, and writes a dump of an app that hangs


def start(bridge, run, script, folder):
    with open(run + ".log", "w") as log:
        return subprocess.Popen([sys.executable, os.path.join(SOURCE, script), bridge, folder, *run.split("-")], stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT,
                                env=dict(os.environ, LUMA_TEST_RUNNER="1", LUMA_TEST_HANG_DUMP=os.path.abspath("HangDump.exe")))


def stop(processes):
    """The checks end their apps when their stdin closes (Harness.py)"""
    for process in processes:
        process.stdin.close()
    deadline = time.time() + QUIT_SECONDS
    for process in processes:
        try:
            process.wait(max(deadline - time.time(), 0))
        except subprocess.TimeoutExpired:
            subprocess.run(["taskkill", "/T", "/F", "/PID", str(process.pid)], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def skip(runs, reason):
    for run, *_ in runs:
        with open(run + ".log", "w") as log:
            log.write(f"  FAIL not run: {reason}\n")


def read_result(run, code):
    """Whether it failed, and its log"""
    with open(run + ".log", errors="replace") as log:
        text = log.read()
    lines = text.splitlines()
    return code != 0 or not any(line.startswith("  0 failures") for line in lines) or any(line.startswith("  FAIL") for line in lines), text


def main(bridge, *arguments):
    RunTools.remove_replacements()
    since = DriverErrors.get_time()
    runs = [argument.split("=", 2) for argument in arguments]
    waiting = [run for run in runs if run[0].startswith("amd-")]
    running = {run[0]: start(bridge, *run) for run in runs if run not in waiting}
    amd, codes = None, {}
    checked = time.time()
    try:
        while running or waiting:
            for name in [name for name, process in running.items() if process.poll() is not None]:
                codes[name] = running.pop(name).returncode
            next_amd = waiting and amd not in running
            # Before each of AMD's too: none starts on a driver that just failed
            if next_amd or not running or time.time() - checked >= CHECK_SECONDS:
                failed, errors = DriverErrors.read(since)
                if failed:
                    break
                checked = time.time()
            if next_amd and codes.get(amd):
                skip(waiting, f"{amd} failed before it")
                waiting = []
            elif next_amd:
                amd = waiting[0][0]
                running[amd] = start(bridge, *waiting.pop(0))
            time.sleep(0.02)
    finally:
        stop(running.values())
    skip(waiting, "a display driver logged an error")
    if failed:
        print(f"The runs were ended at a display driver's error:\n{errors}")
    skipped = os.environ.get("LUMA_TEST_SKIPPED")
    failures = RunTools.report({run: read_result(run, codes.get(run, 1)) for run, *_ in runs}, since, [skipped] if skipped else [])
    RunTools.remove_replacements()
    return failures


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
