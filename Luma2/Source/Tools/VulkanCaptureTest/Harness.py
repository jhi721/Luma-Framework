"""What the check scripts share: runs an app with Luma and calls its dev MCP through the bridge's own code (sys.argv[1], luma_mcp.py)"""
import _thread
import atexit
import contextlib
import importlib.util
import os
import re
import subprocess
import sys
import threading
import time
import zlib

import numpy as np

from RunTools import DUMP_PREFIX, REPLACEMENTS, SKIPPED, is_hdr_on, make_run_folder  # The checks take the last two from here

if "LUMA_GPU_LOCK" not in os.environ:
    sys.exit("Start it through GpuLock.py")

spec = importlib.util.spec_from_file_location("luma_mcp", sys.argv[1])
luma = importlib.util.module_from_spec(spec)
spec.loader.exec_module(luma)

written = set()
failures = []
app_log = []
LIMIT_SECONDS = 60  # Of what ends much sooner, unless the PC is busy
DUMP_SECONDS = 10
game = None


def follow_runner():
    """Runs.py closes this process's stdin to end it early: the app then quits by itself, and the replacements are removed"""
    os.read(0, 1)
    _thread.interrupt_main()


if "LUMA_TEST_RUNNER" in os.environ:
    threading.Thread(target=follow_runner, daemon=True).start()


def own_shaders(source, folder, names, run=os.getpid()):
    """Copies the compiled shaders of `source` to a run's folder and returns their names by hash. Every run reads the same folder of replacements, by hash: `run`
    as the SPIR-V's generator gives each run hashes of its own."""
    hashes = {}
    for name in names:
        with open(os.path.join(source, name + ".spv"), "rb") as file:
            code = bytearray(file.read())
        code[8:12] = run.to_bytes(4, "little")
        with open(os.path.join(folder, name + ".spv"), "wb") as file:
            file.write(code)
        hashes[f"0x{zlib.crc32(code):08X}"] = name
    return hashes


def end_hung(process, folder):
    """Ends an app that hangs, after the stacks of all its threads are in a dump"""
    path = os.path.abspath(os.path.join(folder, f"{DUMP_PREFIX}{time.strftime('%Y%m%d-%H%M%S')}-{process.pid}.dmp"))
    try:
        # Without this script's stdout, which the runner reads until everyone has closed it: a thread of the app that is stuck in a driver can keep it from ending
        writer = subprocess.Popen([os.environ["LUMA_TEST_HANG_DUMP"], str(process.pid), path], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            error = writer.wait(DUMP_SECONDS)
            print(f"  the app hangs, its threads: {path}" if error == 0 else f"  no dump of the app that hangs, error {error & 0xFFFFFFFF:#x}")
        finally:
            writer.kill()
    except (KeyError, OSError, subprocess.TimeoutExpired) as error:
        print(f"  no dump of the app that hangs: {error!r}")
    finally:
        process.kill()


@contextlib.contextmanager
def running(command, quit_time=30, **options):
    """The app until the end of the block: it quits when its stdin closes, within `quit_time` seconds, and must do it without errors"""
    global game
    start = time.time()
    game = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", **options)
    reader = threading.Thread(target=lambda: app_log.extend(game.stdout), daemon=True)
    reader.start()
    try:
        deadline = time.time() + LIMIT_SECONDS
        while game.pid not in luma.backend.list_pids() and game.poll() is None and time.time() < deadline:
            time.sleep(0.01)
        # The first start compiles Luma's shaders before the app's first frame
        while game.poll() is None and time.time() < deadline and not call("status").get("presenting"):
            time.sleep(0.01)
        # Past the frames whose images are all still new
        call("wait_frames", frames=8)
        yield
    finally:
        if game.poll() is None:
            game.stdin.close()
            try:
                game.wait(quit_time)
            except subprocess.TimeoutExpired:
                end_hung(game, options["cwd"])
                with contextlib.suppress(subprocess.TimeoutExpired):  # Its driver can keep it
                    game.wait(5)
                check(f"the app quits in {quit_time} seconds", False, f"pid {game.pid}")
        reader.join(5)
        ending = "still runs" if game.returncode is None else f"exit code {game.returncode & 0xFFFFFFFF:#x}"
        if sys.exc_info()[0] and game.returncode != 0:  # It ended before the block did
            print(f"  FAIL the app ended early, {ending}: " + "".join(app_log[-80:]))  # With a stack of CrashReport.hpp's
    # For the errors in the display driver's log, which don't name the app
    print(f"  pid {game.pid} ran from {time.strftime('%H:%M:%S', time.localtime(start))} to {time.strftime('%H:%M:%S')}")
    check("the app ends without errors", game.returncode == 0, f"{ending}, " + "".join(app_log[-20:]))


def tell(command):
    """Sends the app a command: a letter"""
    game.stdin.write(command)
    game.stdin.flush()


def set_output(folder, mode, more=""):
    """The output format for the next start: "SDR", "HDR10" or "scRGB", and `more` settings. Auto would follow the display's HDR, which the values depend on."""
    os.makedirs(os.path.join(folder, "Luma"), exist_ok=True)
    with open(os.path.join(folder, "Luma", "Luma.toml"), "w", newline="\n") as file:
        file.write(f'[Luma.Display]\nOutputMode = "{mode}"\nLinkOsWhiteLevel = false\nPaperWhite = 203\n{more}')


def read_log(folder):
    with open(os.path.join(folder, "Luma", "Luma.log"), encoding="utf-8", errors="replace") as file:
        return file.read()


def check(name, condition, detail=""):
    print(f"  {'ok  ' if condition else 'FAIL'} {name}{'' if condition else f': {detail}'}")
    if not condition:
        failures.append(name)
    return condition


def skip(what):
    """A part that isn't checked: the runner names it in its last line"""
    print(f"  {SKIPPED}{what}")


NO_HDR = "HDR output, the display's HDR is off"


def finish():
    print(f"  {len(failures)} failures")
    sys.exit(1 if failures else 0)


def wait_ready(name, seconds=60):
    """The app prints "ready" after its steps"""
    deadline = time.time() + seconds
    while not any(line.startswith(("ready", "FAILED")) for line in app_log) and time.time() < deadline:
        time.sleep(0.02)
    return check(name, any(line.startswith("ready") for line in app_log), app_log[-5:])


def check_app():
    """What an app that ran until here checked by itself"""
    print("".join("  " + line for line in app_log))
    problems = [line for line in app_log if line.strip().startswith("FAIL")]
    check("the app's own checks", not problems, f"{len(problems)} failed")


def run_app(command, timeout=90, **options):
    """An app that ends by itself, with a report of its own checks, which is returned"""
    with subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", **options) as process:
        try:
            output, _ = process.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            end_hung(process, options["cwd"])
            print(process.communicate()[0])  # Its last line tells where it hangs
            check(f"the app ends in {timeout} seconds", False, "it was ended")
            return ""
        except:  # follow_runner's too
            process.kill()
            raise
    print(output)
    check("the app's own checks", process.returncode == 0 and "\n0 failures" in output, process.returncode)
    return output


def replace(name, value, stage, code):
    """Writes a replacement of the shader with the hash `value`, removed when the test ends: every run reads the same folder"""
    path = os.path.join(REPLACEMENTS, f"CaptureTest_{name}_{value}.{stage}_5_0.hlsl")
    written.add(path)
    with open(path, "w", newline="\n") as file:
        file.write(code)


@atexit.register
def remove_replacements():
    while written:
        path = written.pop()
        try:
            os.remove(path)
        except OSError as error:  # The others still go
            check("a replacement is removed", False, error)


def call(name, /, **args):
    return luma.call_tool("luma_" + name, {"pid": game.pid, "timeout_ms": LIMIT_SECONDS * 1000, **args})


def try_call(tool, /, **args):
    try:
        return call(tool, **args)
    except RuntimeError as error:
        return {"ok": False, "error": str(error)}


def expect(name, tool, /, **args):
    """The tool's result, or an empty one after reporting why it failed"""
    result = try_call(tool, **args)
    if "wasn't reached" in str(result.get("error")):
        # The frames can have the draw with another hash: DXVK's shaders change (DxvkCheck.py)
        with contextlib.suppress(RuntimeError):
            call("trace_capture")
            result["error"] += f"; a capture after it: {[entry.get('hash') or entry['type'] for entry in call('trace_list', limit=100).get('entries', [])]}"
    check(name, result.get("ok"), result.get("error"))
    return result if result.get("ok") else {}


def list_calls(**args):
    """The calls of a new capture"""
    expect("capture", "trace_capture")
    return expect("trace list", "trace_list", **{"limit": 100, **args}).get("entries", [])


def get_dxvk_environment(gpu, folder, **more):
    return dict(os.environ, DXVK_FILTER_DEVICE_NAME={"nvidia": "NVIDIA", "amd": "AMD"}[gpu], DXVK_LOG_PATH=folder, LUMA_TEST_DXVK_CHOICE="1", **more)  # Its descriptor heaps, which modules with draw callbacks don't leave it


def check_dxvk_log(folder):
    name = next(name for name in ("DxvkCaptureTest_d3d11.log", "DxvkFrameGenerationTest_d3d11.log", "Dxvk9Test_d3d9.log", "Dxvk9SrTest_d3d9.log") if os.path.exists(os.path.join(folder, name)))
    with open(os.path.join(folder, name), encoding="utf-8", errors="replace") as file:
        log = file.read()
    errors = [line for line in log.splitlines() if line.startswith("err:")]
    check("DXVK reports no errors", not errors, errors)
    return log


def get_binding_model(log):
    """How the game's DXVK device binds descriptors: "Descriptor heap", "Descriptor buffer" or "Legacy". It's the log's first: on AMD the process makes another DXVK
    device after it, which Luma hides nothing from. DXVK 2.x has no line for it, only the features it enables."""
    model = re.search(r"Binding model: (.+)", log)
    if model:
        return model[1].strip()
    buffer = re.search(r"descriptorBuffer *: (\d)", log)
    return "Descriptor buffer" if buffer and buffer[1] == "1" else "Legacy"


def wait_for_shaders(folder):
    """An app without a full cache draws before Luma's shaders are there"""
    deadline = time.time() + 60
    while "Shaders: " not in read_log(folder).replace("Shaders: compiling", "") and time.time() < deadline:
        time.sleep(0.1)


def wait_for_pipelines():
    """DXVK draws with pipelines linked from libraries until the optimized ones are compiled, whose pixel shaders are other code: the draws' hashes change once, each when
    its own is there, seconds later on a busy PC. Waits until none of a frame's calls has a linked one."""
    deadline = time.time() + LIMIT_SECONDS
    linked = None
    while linked != [] and time.time() < deadline:
        call("trace_capture")
        entries = [entry for entry in call("trace_list", limit=1000).get("entries", []) if entry.get("hash")]
        linked = [entry["hash"] for entry in entries if entry.get("linked")] if entries else None
    made = [shader["hash"] for shader in call("shader_list", include_unloaded=True).get("shaders", []) if shader["stage"] == "PS"]
    print(f"  pixel shaders made so far: {' '.join(made)}; drawn with: {' '.join(entry['hash'] for entry in entries if entry.get('stage') == 'PS')}")
    check("DXVK draws with its optimized pipelines", linked == [], linked)


def texels(name, **args):
    """A readback's texels [slice, y, x], or None after reporting why there are none"""
    result = expect(name, "read_resource", preview=False, **args)
    return luma.load_readback(result["path"])[0] if result else None


def read(name, wanted, tolerance=0.001, x=None, **args):
    """Checks the texels of a readback, all of them or a column's: `wanted` is per channel"""
    found = texels(name, **args)
    if found is None:
        return
    found = found[0, :, slice(None) if x is None else x, :len(wanted)]
    difference = np.abs(found - np.array(wanted)).max()
    check(name + "'s values", difference <= tolerance, f"{difference} from {wanted}, first texel {found.reshape(-1, len(wanted))[0]}")


def encoded(linear):
    """The SDR image of a linear value the debug draw shows"""
    return linear ** (1 / 2.2)


def shown(name, wanted, tolerance=0.003, x=None, **args):
    """Shows a view and checks the first window's image"""
    state = expect(name, "debug_draw", **args)
    if check(name + " is shown", state.get("shown") and not state.get("problem"), state):
        read(name + " on screen", wanted, tolerance=tolerance, x=x, view="swapchain")
    return state


def fails(name, text, tool, /, **args):
    result = try_call(tool, **args)
    check(name, not result.get("ok") and text in result.get("error", ""), result)


def displayed(mode, code):
    """BT.709 values in units of 80 nits that a swapchain image's code values stand for"""
    if mode == "scRGB":
        return code
    y = np.maximum(code, 0) ** (1 / 78.84375)
    nits = 10000 * (np.maximum(y - 0.8359375, 0) / (18.8515625 - 18.6875 * y)) ** (1 / 0.1593017578125)
    return np.linalg.solve(np.array([[0.6274039, 0.3292830, 0.0433131], [0.0690973, 0.9195404, 0.0113623], [0.0163914, 0.0880133, 0.8955953]]), nits) / 80


def details_of(name, index, **wanted):
    """Checks parts of a call's details: the first entry of a list, only the fields named"""
    entry = expect(name + "'s details", "trace_get", index=index)
    for key, fields in wanted.items():
        found = entry.get(key) or {}
        found = found[0] if isinstance(found, list) and found and isinstance(found[0], dict) else found
        check(f"{name}'s {key}", all(found.get(field) == value for field, value in fields.items()) if isinstance(found, dict) else False, (fields, found))
    return entry
