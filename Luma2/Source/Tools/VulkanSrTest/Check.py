"""Starts the super resolution test's app and checks its own report, Luma's log and what the dev MCP says of the upscaler.

Usage: Check.py <luma_mcp.py> <the run's folder> nvidia|amd classic|publishing|nodll|olddll|noextensions|refusing|fsr3|xess|lumataa|lumataalow|lumataahigh|d3d9|d3d9old|bridge|<one of Run.py's HELPERS, after one of those three for its app> <the provider it must get>
"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Harness import call, check, check_app, check_dxvk_log, expect, finish, get_dxvk_environment, list_calls, read_log, run_app, running, set_output, texels, wait_ready

import numpy as np

BRIDGE, FOLDER, GPU, MODE, PROVIDER = sys.argv[1:6]
IN_HELPER = os.environ.get("LUMA_TEST_ARCH") == "x86" or MODE.startswith("bridge")  # The upscalers of the SDKs are in the 64 bit helper
IS_BRIDGE_APP = MODE.startswith("bridge")  # 64 bit, with the validation layer
if IS_BRIDGE_APP:
    MODE = MODE.removeprefix("bridge") or "classic"
DXVK = next((version for version in ("d3d9old", "d3d9") if MODE.startswith(version)), "")
HELPER = MODE.removeprefix(DXVK)  # How it fails, in the runs about that
HELPER = HELPER if HELPER in ("killed", "version", "late", "refuse", "slow", "die", "hang", "hangpresent", "hangfences", "destroy", "noreply") else ""
AUTO = MODE in ("classic", "publishing", "nodll", "olddll", "noextensions", "refusing")
SUPPORTED = [] if MODE == "noextensions" else ["Luma TAA"]
if IN_HELPER and MODE == "nodll":
    SUPPORTED += ["FSR 3"]
if MODE not in ("nodll", "noextensions", "lumataa"):
    SUPPORTED += {"nvidia": ["DLSS", "XeSS"], "amd": ["XeSS"]}[GPU]
    if MODE != "olddll":
        SUPPORTED += ["FSR 3"]
    if IN_HELPER and GPU == "nvidia":  # The D3D11 one runs there, but only for who chooses it
        SUPPORTED += ["FSR 4"]
    if MODE == "refusing" and "DLSS" in SUPPORTED:
        SUPPORTED.remove("DLSS")
COMMAND = [os.path.join(FOLDER, "VulkanSrBridgeTest.exe" if IS_BRIDGE_APP else "VulkanSrTest.exe"), GPU, PROVIDER, os.path.join(FOLDER, "vulkan-1.dll"), "validate"]
ENVIRONMENT = dict(os.environ, VK_KHRONOS_VALIDATION_VALIDATE_SYNC="1")


def shown(name, size, **args):
    """The view is on screen, where the game draws nothing itself"""
    state = expect(name + " on screen", "debug_draw", **args)
    if check(name + " is shown", state.get("shown") and not state.get("problem") and state.get("size") == [*size, 1, 1], state):
        image = texels("the screen with " + name, view="swapchain")
        check(name + " is on it", image is not None and image[..., :3].max() > 0.1, "")


def check_debug_draw(index):
    shown("what it wrote", (1280, 720), index=index)
    target = expect("the pass on screen", "debug_draw").get("target", "")
    check("it's the run at the index", target.startswith("Super Resolution (") and target.endswith(" #0 (RTV0)"), target)
    for slot, (name, size) in enumerate((("the color", (640, 360)), ("the depth", (640, 360)), ("the motion vectors", (640, 360)), ("the exposure", (1, 1)))):
        if name == "the motion vectors":  # Too small to see
            state = expect(name + " on screen", "debug_draw", index=index, view="srv", slot=slot)
            check(name + " are shown", state.get("shown") and state.get("size") == [*size, 1, 1], state)
        else:
            shown(name, size, index=index, view="srv", slot=slot)
    state = expect("a view it doesn't have", "debug_draw", index=index, view="srv", slot=5)
    check("why it isn't shown", not state.get("shown") and "has no srv at slot 5" in (state.get("problem") or ""), state)
    state = expect("the debug draw off", "debug_draw", off=True)
    check("the debug draw is off", state.get("active") is False, state)
    image = texels("the screen after it", view="swapchain")
    check("the game's screen is back", image is not None and image[..., :3].max() < 0.01, "")


def check_debug_view(index, before):
    """FSR's own debug view, which the others don't have"""
    expect("the debug view", "set_setting", name="Development.SuperResolution.DebugView", value="true")
    call("wait_frames", frames=8)
    after = texels("the output with the debug view", index=index)
    expect("the debug view off", "set_setting", name="Development.SuperResolution.DebugView", value="false")
    if after is not None:
        # The scene moves between the two, which leaves about as many texels of each value
        values = [np.sort((image[..., :3] / (1 + image[..., :3])).reshape(-1)) for image in (before, after)]
        difference = np.abs(values[1] - values[0]).mean() / values[0].mean()
        check("the debug view is FSR's only", (difference > 0.05) == PROVIDER.startswith("FSR"), difference)


def check_mcp():
    state = expect("the upscaler's state", "sr_state")
    wanted = {"user_type": "Auto" if AUTO else PROVIDER, "active_type": PROVIDER, "drew_this_frame": True, "output_width": 1280, "output_height": 720, "render_width": 640, "render_height": 360,
              "hdr": True, "inverted_depth": True, "jitter_phases": 32}
    check("its values", all(state.get(name) == value for name, value in wanted.items()), state)
    check("its jitter", abs(state.get("jitter_x", 1)) <= 0.5 and abs(state.get("jitter_y", 1)) <= 0.5, state)
    check("the providers that work", {backend["name"] for backend in state.get("backends", []) if backend["supported"]} == set(SUPPORTED), state.get("backends"))
    reasons = {backend["name"]: backend["refusal"] for backend in state.get("backends", []) if backend.get("refusal")}
    check("the providers that can't run it, and why", list(reasons) == ["FSR 3"] and "made no context" in reasons["FSR 3"] if MODE == "refusing" else
          len(reasons) == 4 and set(reasons.values()) == {"the instance is older than Vulkan 1.1"} if IN_HELPER and MODE == "lumataa" else not reasons, reasons)

    capture = expect("the upscaler's last draw", "sr_capture")
    check("its values", (capture.get("active_type"), capture.get("render_width"), capture.get("render_height"), capture.get("output_width"), capture.get("output_height")) ==
          (PROVIDER, 640, 360, 1280, 720), capture)

    entries = list_calls(include_vs=True, limit=50)
    names = [entry.get("name") for entry in entries]
    if not check("the upscaler and its copy are in the capture", f"Super Resolution ({PROVIDER})" in names and "Super Resolution copy" in names, names):
        return
    index = entries[names.index(f"Super Resolution ({PROVIDER})")]["index"]
    details = expect("its details", "trace_get", index=index)
    roles = [view.get("role") for view in details.get("srvs", []) + details.get("rtvs", [])]
    check("its images by role", roles == ["Color", "Depth", "Motion Vectors", "Exposure", "Output"], roles)
    color = texels("the color it read", index=index, view="srv", slot=0)
    exposure = texels("the exposure it read", index=index, view="srv", slot=3)
    output = texels("what it wrote", index=index)
    if color is not None and exposure is not None and output is not None:
        check("the color's size and range", color.shape[1:3] == (360, 640) and abs(color[..., 0].max() - 12) < 0.01, (color.shape, color.max()))
        check("the exposure's value", exposure.shape[1:3] == (1, 1) and abs(exposure[0, 0, 0, 0] - 0.5) < 0.001, exposure)
        check_debug_draw(index)
        check_debug_view(index, output)
        check("the output's size and range", output.shape[1:3] == (720, 1280) and output[..., 0].max() > 9 and np.isfinite(output).all(), (output.shape, output.max()))


def check_helper_log():
    log = read_log(FOLDER)
    lines = [line.split("] ", 1)[1] for line in log.splitlines() if "SR bridge" in line]
    print("".join(f"       {line}\n" for line in lines), end="")
    # The app also ends the real one before the others
    wanted = {"version": ["is of another Luma version, install both from the same archive"], "killed": [], "refuse": [], "late": [], "slow": [], "destroy": [], "noreply": [],
              "die": ["no reply from Luma-Upscaler.exe for DLSS (process status 0x9)"]}.get(HELPER, ["no reply from Luma-Upscaler.exe for DLSS (process status 0x5b4, it took too long)"])
    check("the helper's end is logged once", all(sum(text in line for line in lines) == 1 for text in [*wanted, "ended, it's started again"]), lines)
    check("nothing else is", sum(("no reply" in line or "another Luma version" in line) for line in lines) == len(wanted), lines)
    starts = sum("is ready" in line for line in lines)
    check("its starts", starts == {"version": 1, "killed": 2, "late": 2, "refuse": 2, "slow": 2, **({} if DXVK else {"destroy": 2, "noreply": 2})}.get(HELPER, 3), starts)
    errors = [line for line in log.splitlines() if "[ERROR]" in line]
    check("the log's errors", len(errors) == (HELPER == "refuse") and all("the 64 bit helper couldn't draw 640x360 to 1280x720" in line for line in errors), errors)


def check_log():
    log = read_log(FOLDER)
    if PROVIDER == "DLSS" and not IN_HELPER:
        made = [line.split("flags ")[1] for line in log.splitlines() if "SR: Vulkan DLSS makes" in line]
        # HDR, motion vectors at the render resolution, inverted depth: no auto exposure (0x40). Preset K only where the test asks for it.
        # Auto exposure's flag is only there in the step that asks for it
        check("DLSS's flags", len(made) >= 5 and set(made) == {"0xB, preset 0", "0xB, preset 11", "0x4B, preset 11"}, made)
    if PROVIDER == "XeSS" and not IN_HELPER:
        made = {line.split("flags ")[1] for line in log.splitlines() if "SR: Vulkan XeSS makes" in line}
        # HDR, inverted depth and the game's exposure (0x4, but where it gives none): no auto exposure (0x100). The mask (0x8) only where the test gives one.
        check("XeSS's flags", made == {"0x2", "0x6", "0xE", "0x102"}, made)
        modes = {line.split("XeSS makes ")[1].split(", flags")[0] for line in log.splitlines() if "SR: Vulkan XeSS makes" in line}
        # Its mode without upscaling, and for a dynamic resolution the one that takes every size
        check("XeSS's quality modes", "960x540 from 960x540, quality 106" in modes and "1280x720 from 640x360, quality 100" in modes and len(modes) == 4, modes)
    if PROVIDER == "FSR 3" and not IN_HELPER:
        made = {line.split("flags ")[1] for line in log.splitlines() if "SR: Vulkan FSR 3 makes" in line}
        # HDR, inverted and infinite depth. Auto exposure (0x20) and dynamic resolution (0x40) only in their steps. Development's builds check and can
        # show their state (0x280).
        check("FSR's flags", made == {f"0x{flags | (0 if MODE == 'publishing' else 0x280):X}" for flags in (0x19, 0x39, 0x59)}, made)
        check("its version", "SR: Vulkan FSR 3." in log, "")
    if MODE == "olddll":
        check("FSR's dll is said to be another", "amd_fidelityfx_upscaler_vk.dll has no ffx" in log, "")
    for name in ("DLSS", "FSR 3", "FSR 4", "XeSS", "Luma TAA"):
        if name not in SUPPORTED:
            lines = [line for line in log.splitlines() if f"SR: Vulkan {name}" in line]
            if name == "Luma TAA" or IN_HELPER:  # The module turned it off, or the build is without it
                check(f"nothing is logged of {name}", not lines, lines)
            else:
                check(f"why {name} doesn't work is logged once", len(lines) == 1 and ("not available" in lines[0] or "unavailable" in lines[0]), lines)
    # What the steps that ask for the impossible get, once each: every provider the first ones, then the one that runs
    provoked = ["super resolution doesn't run, the game's render pass can't be left: the draw is in an occlusion query, conditional rendering or transform feedback",
                "super resolution doesn't run, the draw is too small",
                "super resolution doesn't run, \"sr_output\" is 64x64, smaller than the output's 1280x720",
                "super resolution doesn't run, \"sr_output\" is neither a storage image nor a color target",
                "super resolution doesn't run, \"sr_output\" can only be written by a draw, which its queue doesn't have",
                "super resolution doesn't run, an image can't be used: it can't be \"sr_color\" of the shader: they have other dimensions"] if PROVIDER != "None" else []
    too_large = [f"super resolution doesn't run with Luma TAA, {reason}" for reason in ("the render resolution is above the output's", "the draw's render resolution isn't one that the game announced")]
    refused = "the 64 bit helper couldn't draw 640x360 to 320x180 (see Luma-Upscaler.log)" if IN_HELPER else "NGX made no feature (0xBAD00005), 640x360 to 320x180"
    provoked += {"DLSS": [f"super resolution doesn't run with DLSS, {refused}"],
                 "FSR 3": [] if IN_HELPER else ["super resolution doesn't run with FSR 3, the transparency mask is an image with several mips or layers, which FSR can't take"],
                 "Luma TAA": too_large}.get(PROVIDER, [])
    # Auto goes on after DLSS where FSR isn't there to take it, and after FSR 3, which refused the mask before
    if (MODE == "olddll" and PROVIDER == "DLSS") or (AUTO and PROVIDER == "FSR 3"):
        provoked += too_large
    if MODE == "refusing":  # Each of FSR's kinds of contexts, before Auto goes on with Luma TAA
        provoked += [f"super resolution doesn't run with FSR 3, it made no context (5), 640x360 to 1280x720, flags 0x{flags:X}" for flags in (0x299, 0x2B9, 0x2D9)]
    errors = [line.split("[ERROR] ", 1)[1].removeprefix("Vulkan: ") for line in log.splitlines() if "[ERROR]" in line]
    check("the log's errors are those the steps ask for", sorted(errors) == sorted(provoked), {"more": [line for line in errors if line not in provoked], "missing": [line for line in provoked if line not in errors], "all": errors})


set_output(FOLDER, "SDR")
if not AUTO:
    ENVIRONMENT["LUMA_TEST_PROVIDER"] = PROVIDER
if quality := {"lumataalow": "0", "lumataahigh": "2"}.get(MODE):
    ENVIRONMENT["LUMA_TEST_QUALITY"] = quality
if variable := {"refusing": "LUMA_TEST_REFUSING", "lumataa": "LUMA_TEST_GAME_DEVICE"}.get(MODE):
    ENVIRONMENT[variable] = "1"
if HELPER:
    ENVIRONMENT["LUMA_TEST_HELPER"] = HELPER
if HELPER or DXVK:
    del ENVIRONMENT["LUMA_TEST_PROVIDER"]
if DXVK:
    run_app([os.path.join(FOLDER, "Dxvk9SrTest.exe"), PROVIDER, os.path.join(FOLDER, "vulkan-1.dll"), "2" if DXVK == "d3d9old" else "3"], cwd=FOLDER, env=get_dxvk_environment(GPU, FOLDER, **{name: value for name, value in ENVIRONMENT.items() if name not in os.environ}))
    check_dxvk_log(FOLDER)
    if HELPER:
        check_helper_log()
    else:
        errors = [line for line in read_log(FOLDER).splitlines() if "[ERROR]" in line or ("[WARNING]" in line and "SR bridge" in line)]
        check("nothing failed in the log", not errors, errors)
    finish()
if HELPER in ("destroy", "noreply"):
    run_app(COMMAND, cwd=FOLDER, env=ENVIRONMENT)
    check_helper_log()
    finish()
if HELPER:
    with running(COMMAND, cwd=FOLDER, env=ENVIRONMENT):
        wait_ready("the app did all its frames")
    check_app()
    check_helper_log()
    finish()
if MODE not in ("publishing", "nodll", "olddll", "noextensions"):
    with running(COMMAND, cwd=FOLDER, env=ENVIRONMENT):
        if wait_ready("the app did all its steps") and PROVIDER != "None":
            check_mcp()
    check_app()
else:
    if MODE == "noextensions":
        ENVIRONMENT["LUMA_TEST_NO_EXTENSIONS"] = "1"
    run_app(COMMAND, cwd=FOLDER, env=ENVIRONMENT)
check_log()
finish()
