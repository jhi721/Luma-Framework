"""Runs LateTest.exe with Luma and checks the readbacks and the debug draw of calls whose descriptors are only known when they're submitted, and of what can't be created.

Usage: LateCheck.py <luma_mcp.py> <build folder> nvidia|amd late
"""
import os
import sys
import threading
import time

import Harness
from Harness import check, encoded, expect, fails, finish, luma, make_run_folder, own_shaders, read, running, shown, tell, try_call

FOLDER, GPU, MODE = sys.argv[2:5]
FILES = [os.path.join(FOLDER, "LateTest.exe"), os.path.join(FOLDER, "Luma2", "vulkan-1.dll")]
RUN = make_run_folder(os.path.join(FOLDER, f"{GPU}-{MODE}"), FILES)
EXE, DLL = (os.path.join(RUN, os.path.basename(file)) for file in FILES)
by_name = {shader: value for value, shader in own_shaders(FOLDER, RUN, ("FillVS", "ColorPS", "PairCS", "InSecondaryCS", "HeldCS", "SwapCS")).items()}
FIRST, SECOND, IN_SECONDARY = [encoded(0.25), 0, 0], [0, encoded(0.5), 0], [0, 0, encoded(0.75)]


def check_debug_draw():
    pair = {"hash": by_name["PairCS"], "view": "srv", "slot": 0}
    shown("the texture of the frame's first call", FIRST, instance=0, options="tonemap=0,auto_gamma=0,linear_to_gamma=0,gamma_to_linear=0", **pair)
    shown("the texture of the second one, in another command buffer", SECOND, instance=1, **pair)
    shown("the texture of the last one", SECOND, **pair)
    shown("a secondary command buffer's", IN_SECONDARY, hash=by_name["InSecondaryCS"], view="srv", slot=0)
    shown("one that goes when it isn't drawn", FIRST, instance=0, options="auto_clear_texture=1", **pair)
    state = expect("the debug draw off", "debug_draw", off=True, options="auto_clear_texture=0")
    check("the debug draw is off", state.get("active") is False, state)


def check_buffers():
    """The copy is of the last frame's buffer, which is destroyed in every second frame: the layer ends the app at a copy of one"""
    fails("a buffer that is another one every second frame", "changes from frame to frame", "read_resource", hash=by_name["SwapCS"], view="srv", slot=3)


def check_held():
    """The commands of a read that timed out are submitted together with the next one's"""
    held = {"hash": by_name["HeldCS"], "view": "srv", "slot": 0, "preview": False}
    tell("h")
    expect("frames that keep the commands", "wait_frames", frames=3)
    fails("a read whose commands aren't submitted", "timed out", "read_resource", timeout_ms=500, **held)
    busy, replies = "another readback is running", [{"error": "another readback is running"}]

    def keep_reading():
        client = luma.Backend()  # Two threads can't share one
        while busy in replies[0].get("error", ""):  # The probe below
            replies[0] = client.call("read_resource", {"pid": Harness.game.pid, "timeout_ms": Harness.LIMIT_SECONDS * 1000, "hash": held["hash"], "view": "srv", "slot": 0})
        client.close()

    reader = threading.Thread(target=keep_reading)
    reader.start()
    # Luma does one at a time: once a probe is refused, the reader's waits. Then the app records its copy.
    probe, deadline = {}, time.time() + Harness.LIMIT_SECONDS
    while busy not in probe.get("error", "") and time.time() < deadline:
        probe = try_call("read_resource", hash=by_name["ColorPS"], preview=False)
        time.sleep(0.01)
    check("the next read waits", busy in probe.get("error", ""), probe)
    expect("frames with its copy", "wait_frames", frames=3)
    tell("r")
    reader.join()
    if check("the next read", replies[0].get("ok"), replies[0]):
        luma.postprocess_resource(replies[0], {"preview": False})
        found = luma.load_readback(replies[0]["path"])[0]
        check("the next read's values", tuple(found[0, 7, 5]) == (0, 0.5, 0, 1), found[0, 7, 5])


def check_refusals():
    drawn = {"hash": by_name["ColorPS"]}
    tell("d")
    expect("a frame after it", "wait_frames", frames=2)
    reads = expect("two targets, the first of which can't be resolved", "read_pass", reads=["depth", "rtv:0"], max_mb=1, **drawn).get("reads", [{}, {}])
    check("the depth's error", "couldn't be created" in reads[0].get("error", ""), reads)
    check("the color is within the budget the depth didn't use", "error" not in reads[1] and reads[1].get("width") == 512, reads)
    for problem in ("(VkResult -10)", "there is no memory left"):
        tell("m")
        expect("a frame after it", "wait_frames", frames=2)
        fails(f"a buffer that couldn't be created: {problem}", problem, "read_resource", **drawn)
    tell("m")
    expect("a frame after it", "wait_frames", frames=2)
    read("a read with memory again", [0.5, 0.25, 0.125, 1], tolerance=0.003, **drawn)


Harness.set_output(RUN, "SDR")
with running([EXE, GPU, DLL], cwd=RUN):
    check_debug_draw()
    read("a read of a secondary command buffer's, whose first primary one was recorded again without it", [0, 0, 0.75, 1], hash=by_name["InSecondaryCS"], view="srv", slot=0)
    check_held()
    check_refusals()
    check_buffers()
finish()
