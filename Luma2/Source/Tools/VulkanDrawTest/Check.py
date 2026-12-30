"""Starts an app with the draw test's module and checks its own report and what the dev MCP says of Luma's passes, textures and samplers.

Usage: Check.py <luma_mcp.py> <the run's folder> nvidia|amd classic|modern|upgraded|upgradedmodern|publishing|effects|uploads|variants|replaced|replacedpublishing|readback|readbackpublishing|tracking|trackingdred|drawcost|cost|lostdevice|ways|motion|passes|passescopied|passesplain|latency|latencygame|latencyids|display|displaypublishing|surface|recipes|recipesobjects|recipespublishing|reshade|reshadelayer|reshadereal|dlssg|fsrfg|dlssgidle|fsrfgidle|dxvkdlssg|dxvkfsrfg|dxvkoffvsync30|dxvkvsync30|dxvkvsync30fsr|dxvkvsync30taa|dxvkvsync5|xessfg|xessfgidle|fgmeasure|dxvkxessfg|bridgedlssg|bridgefsrfg|split|sets|buffer|heap|d3d9|d3d9amd|d3d9old|d3d9publishing
cost: the folders of its other builds follow, as <build>=<folder> (Run.py's do_cost).
"split" before classic, modern, publishing, tracking, variants, recipes or a DXVK mode: with a split before each draw and dispatch.
"""
import contextlib
import ctypes
import hashlib
import io
import json
import os
import random
import re
import shutil
import statistics
import struct
import subprocess
import sys
import threading
import time
import zlib

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
import DriverErrors
import Harness
from Harness import app_log, call, check, check_app, check_dxvk_log, details_of, displayed, encoded, expect, fails, finish, get_binding_model, get_dxvk_environment, is_hdr_on, read, read_log, run_app, running, set_output, shown, skip, tell, texels, wait_for_pipelines, wait_for_shaders, wait_ready

import numpy as np

BRIDGE, FOLDER, GPU, MODE = sys.argv[1:5]
SPLITS = MODE.startswith("split") and MODE != "split"  # The module splits the app's command buffers, and nothing may look different
if SPLITS:
    MODE = MODE.removeprefix("split")
    os.environ["LUMA_TEST_SPLIT"] = "draws"
MODULE = os.path.join(FOLDER, "vulkan-1.dll")
VALIDATED = dict(os.environ, VK_KHRONOS_VALIDATION_VALIDATE_SYNC="1")


def is_texel(name, found, wanted, tolerance=0.001):
    if found is not None:
        check(name, np.allclose(found, wanted, atol=tolerance, rtol=0, equal_nan=True), f"{found} instead of {wanted}")


def list_calls():
    return Harness.list_calls(include_vs=True, limit=200)


def has_hdr():
    if is_hdr_on():
        return True
    skip(Harness.NO_HDR)
    return False


def check_mv_view(passes):
    """A game's MV Debug View (Main.cpp's ShowDebugView), switched as the dev MCP does it"""
    plain = "tonemap=0,auto_gamma=0"
    game = texels("the app's image", view="swapchain")
    before = expect("the debug draw's options", "debug_draw", options=plain).get("options")

    def switch(value):
        expect(f"mode {value}", "set_dev_value", name="mv_debug_view", value=value)
        call("wait_frames", frames=8)

    def is_games(name):
        image = texels(name, view="swapchain")
        if image is not None and game is not None:
            is_texel(name + " is the app's", image, game, 0.003)

    for mode, name, slot, wanted, option in ((1, "the motion vectors", 1, [1, 1, encoded(0.75)], "abs"), (2, "the mask", 0, [encoded(0.75)] * 3, "red_only")):
        switch(mode)
        state = shown(name, wanted)
        check(f"{name}: the target and the options", state.get("target") == f"DrawTest fullscreen last (RTV{slot})" and state["options"][option] == state["options"]["auto_clear_texture"] == 1, state)
    shown("the mask, inverted by the user", [encoded(0.25)] * 3, options="invert_colors=1")
    expect("the option back", "debug_draw", options="invert_colors=0")
    switch(3)
    is_games("the screen with a mask that no frame makes")
    switch(1)
    switch(0)
    state = expect("the state after the view", "debug_draw")
    check("the view gives back what it set", state.get("active") is False and state.get("options") == before, state)
    is_games("the screen after the view")
    # Another target takes over, with its own options
    switch(1)
    if "DrawTest fullscreen" in passes:
        state = shown("another target over the view", [encoded(0.75), encoded(0.5), encoded(0.375)], index=passes["DrawTest fullscreen"], options="abs=1")
        check("the other target's option", state.get("options") == dict(before, abs=1), state)
        call("wait_frames", frames=8)
        value = [entry for entry in expect("the settings", "get_settings").get("settings", []) if entry["key"] == "mv_debug_view"]
        check("the setting is off then", len(value) == 1 and value[0]["value"] in (0, "Off"), value)
        check("the other target stays", expect("the other target", "debug_draw").get("active"))
    expect("the debug draw off", "debug_draw", off=True, options="abs=0,tonemap=1,auto_gamma=1")


def get_hash(shader):
    with open(os.path.join(FOLDER, shader + ".spv"), "rb") as file:
        return f"0x{zlib.crc32(file.read()):08X}"


def check_lumas_passes(passes):
    """What a capture and the readbacks say of Luma's own passes"""
    def constants(entry):
        return {(buffer["slot"], buffer.get("space", 0)): buffer["fields"][0]["value"] for buffer in entry.get("cbs", [])}

    target = {"format": "R16G16B16A16_FLOAT", "size": [64, 64, 1, 1]}
    entry = details_of("the fullscreen pass", passes["DrawTest fullscreen"], rtvs={"slot": 0, "debug_name": "test_rt", **target}, draw={"vertex_count": 4, "indexed": False},
                       srvs={"slot": 0, "debug_name": "zero"})
    check("both its targets", [view.get("debug_name") for view in entry.get("rtvs", [])] == ["test_rt", "test_rt_2"], entry)
    check("its viewport and shaders", entry.get("viewport0") == [0, 0, 64, 64] and [shader.get("luma_shader") for shader in entry.get("shaders", [])] == ["Copy_VS", "DrawTest_PS"], entry)
    check("its constants and Luma's", constants(entry) == {(0, 0): "0.5, 0.25, 0.125, 1", (12, 7): "0, 0, 0.25, 0"}, constants(entry))
    index = passes["DrawTest compute"]
    entry = details_of("the compute pass", index, uavs={"slot": 0, "debug_name": "test_uav", **target}, draw={"dispatch": [8, 8, 1]})
    check("the game's image and Luma's texture it reads", [(view["slot"], view.get("space", 0), view.get("role")) for view in entry.get("srvs", [])] == [(0, 0, "source"), (112, 7, "test_rt")], entry)
    check("its constants", constants(entry).get((0, 0)) == "0.5, 0.25, 0.125, 1", constants(entry))
    for name, pass_index, slot, space, wanted in (("the compute pass's constants", index, 0, 0, "c0: 0.5 0.25 0.125 1 |"), ("the fullscreen pass's LumaData", passes["DrawTest fullscreen"], 12, 7, "c0: 0 0 0.25 0 |")):
        rows = expect(name, "read_cbuffer", index=pass_index, slot=slot, space=space).get("rows", [""])
        check(name + " when read", rows[0].startswith(wanted), rows)
    read("a texture of Luma's a pass reads", [0.75, 0.5, 0.375, 1.25], index=index, view="srv", slot=112, space=7)
    reads = expect("the pass's views of one frame", "read_pass", index=index, reads=["srv:0", "uav:0"]).get("reads", [])
    check("they are all read", len(reads) == 2 and not any("error" in entry for entry in reads), reads)
    reads = expect("a pass's constants with its views", "read_pass", index=index, reads=["uav:0", "cb:0"]).get("reads", [])
    check("only luma_read_cbuffer has them", len(reads) == 2 and "error" not in reads[0] and "read by luma_read_cbuffer" in reads[1].get("error", ""), reads)


def check_call_options():
    """The debug draw's options that change the call it shows, on the hooked draw: additive, then again as an indirect one"""
    hooked = get_hash("HookedPS")

    def read_both(name):
        return [texels(f"{name}: draw {instance}", hash=hooked, instance=instance) for instance in range(2)]

    before = read_both("with blending")
    state = expect("the hooked draw without blending", "debug_draw", hash=hooked, instance=0, options="disable_blends=1")
    check("its blending is disabled", state.get("shown") and not state.get("option_problem"), state)
    without = read_both("without blending")
    expect("blending again", "debug_draw", options="disable_blends=0")
    after = read_both("with blending again")
    if any(image is None for image in before + without + after):
        return
    added = np.array([1.125, 0.75, 0.75, 1])  # To what the first draw left
    is_texel("the draw, blended", before[0][0, 20, 20], added + [0.125, 0.09375, 0.125, 0.0625])
    is_texel("the draw, unblended", without[0][0, 20, 20], added)
    second = before[1] - before[0]
    check("the next draw with the same pipeline still blends", np.any(second, axis=-1).sum() > 50 and np.array_equal(without[1] - without[0], second), np.abs(without[1] - without[0] - second).max())
    check("the draws are as before", all(np.array_equal(*pair) for pair in zip(before, after)))

    # A call that a pass of Luma's replaces
    for value, color in ((1, [0.5, 0.25, 0.125]), (2, [1, 0.75, 0.5])):
        kind = ("a fullscreen pass", "a dispatch")[value - 1]
        expect(f"the draw is replaced by {kind}", "set_dev_value", name="test_replacing", value=value)
        call("wait_frames", frames=4)
        shown(f"{kind} in place of the draw", [encoded(part) for part in color], hash=hooked, instance=0, options="tonemap=0,auto_gamma=0,replaced_pass=1")
        state = expect("the game's target", "debug_draw", hash=hooked, instance=0, options="replaced_pass=0")
        image = texels("the game's target on screen", view="swapchain")
        if image is not None:
            is_texel("the target has what was in it", image[0, 7, 19, :3], [encoded(part) for part in (0.125, 0.09375, 0.125)], 0.003)
        state = expect("the replaced draw with frozen inputs", "debug_draw", hash=hooked, instance=0, options="freeze_inputs=1,replaced_pass=1")
        check("they can't be", "the game's module replaced the call" in (state.get("option_problem") or ""), state)
        state = expect("a view the pass doesn't have", "debug_draw", hash=hooked, instance=0, view="srv", slot=9)
        check("the view's problem", "no pass of Luma's in place of the call has such a view" in (state.get("problem") or ""), state)
    expect("the draw isn't replaced", "set_dev_value", name="test_replacing", value=0)
    expect("the debug draw off", "debug_draw", off=True, options="replaced_pass=0,tonemap=1,auto_gamma=1")


def check_actions():
    """The trace's actions on the app's shaders, and on one that Luma replaces"""
    for shader, wanted, args in (("HookedPS", [1.125, 0.09375, 1.125, 1.0625], {"instance": 0}), ("ReplacedPS", [1, 0, 1, 1], {}), ("ReplacedPS", [1, 0, 1, 1], {"slot": 1}),
                                 ("FillCS", [1, 0, 1, 1], {"instance": 0, "view": "uav", "slot": 3, "space": 1})):
        value = get_hash(shader)
        before = texels(f"{shader} before", hash=value, **args)
        state = expect(f"{shader} in purple", "shader_state", hash=value, action="purple")
        check(f"{shader} can be purple", state.get("action") == "purple" and state.get("applied") and not state.get("action_error"), state)
        purple = texels(f"{shader} in purple", hash=value, **args)
        state = expect(f"{shader} back", "shader_state", hash=value, action="normal")
        check(f"{shader} isn't purple any more", state.get("applied"), state)
        after = texels(f"{shader} back", hash=value, **args)
        if before is not None and purple is not None and after is not None:
            is_texel(f"{shader}'s purple", purple[0, 20, 20], wanted)
            check(f"{shader} is as before", np.array_equal(before, after))
    value = get_hash("LastPS")
    outcomes = []
    for action in ("skip", "normal"):
        check(f"LastPS's action {action}", expect("a shader's action", "shader_state", hash=value, action=action).get("action") == action)
        outcomes.append({entry.get("outcome") for entry in list_calls() if entry.get("hash") == value})
    check("the draw is skipped, then not", outcomes == [{"skipped_by_trace"}, {None}], outcomes)


def check_native():
    set_output(FOLDER, "SDR")
    with running([os.path.join(FOLDER, "VulkanDrawTest.exe"), GPU, MODE, MODULE, "validate"], cwd=FOLDER, env=VALIDATED):
        wait_ready("the app did all its steps")

        # The last step is on: a fullscreen and a compute pass before the hooked draw
        entries = list_calls()
        passes = {entry["name"]: entry["index"] for entry in entries if str(entry.get("name", "")).startswith("DrawTest")}
        if check("Luma's passes are in the capture by name", set(passes) == {"DrawTest fullscreen", "DrawTest compute", "DrawTest kept"}, [entry.get("name") for entry in entries]):
            read("the fullscreen pass's target", [0.75, 0.5, 0.375, 1.25], index=passes["DrawTest fullscreen"])
            read("its second target", [1.5, 1, 0.75, 2.5], index=passes["DrawTest fullscreen"], slot=1)
            output = texels("the compute pass's output", index=passes["DrawTest compute"], view="uav")
            source = texels("the game's image it reads", index=passes["DrawTest compute"], view="srv")
            if output is not None and source is not None:
                is_texel("its output has what it read", output[0, 5, 5], source[0, 5, 5] + [1.25, 0.75, 0.5, 2.25])
                is_texel("the game's image when it's read", source[0, 5, 5], [0.125, 0.09375, 0.125, 0.0625])

            # It reads the target of the subpass it's called in: what the pass cleared it to, then what the first subpass drew too
            kept = [entry["index"] for entry in entries if entry.get("name") == "DrawTest kept"]
            if check("a pass in each subpass", len(kept) == 3, kept):
                for index, wanted in zip(kept, ([0.75, 0.5, 0.375, 1.25], [0.75, 0.5, 0.375, 1.25], [0.875, 0.65625, 0.53125, 1.5625])):
                    read(f"what it reads in subpass {kept.index(index)}", wanted, index=index)

        vulkan = expect("status", "status").get("vulkan") or {}
        budget = vulkan.get("video_memory") or {}
        check("the video memory's budget", budget.get("dedicated_mb", 0) > 0 and budget.get("budget_mb", 0) > 0 and budget.get("current_usage_mb", 0) > 0, budget)
        memory = vulkan.get("game_memory") or {}
        calls = memory.get("calls") or {}
        check("the app's images, buffers and memory are counted", all(calls.get(name, {}).get("count", 0) > 0 and calls[name]["ms"] >= calls[name]["worst_ms"] > 0 for name in ("allocate_memory", "create_image", "create_buffer"))
              and memory.get("frames", 0) > 0 and memory.get("allocated_mb", 0) > 0, memory)
        textures = {texture["name"]: texture for texture in vulkan.get("luma_textures", [])}
        wanted = {"test_rt": [64, 64, 1], "test_uav": [64, 64, 1], "test_mips": [8, 8, 1], "test_lut": [3, 3, 3], "test_sized": [224, 1, 1], "test_file": [4, 4, 1]}
        check("the textures are listed", all(name in textures and textures[name]["size"] == size for name, size in wanted.items()), textures)
        check("their mips and origin", (textures.get("test_mips") or {}).get("mips") == 4 and (textures.get("test_file") or {}).get("file"), textures)
        check("a texture nothing made isn't", "test_never" not in textures, textures)
        if MODE.startswith("upgraded"):  # The frame's eight targets of 8 bits and the threads'
            upgrades = (expect("the upgrades' status", "status").get("resources") or {}).get("vulkan") or {}
            check("the app's targets are upgraded", upgrades.get("images", 0) >= 10 and upgrades.get("converted_copies", 0) > 0, upgrades)
        check("the pipelines made for upgraded targets are counted", (vulkan.get("format_variants", 0) > 0) == MODE.startswith("upgraded"), vulkan.get("format_variants"))
        check("the pipelines and samplers are counted", vulkan.get("luma_pipelines", 0) > 0 and vulkan.get("upgraded_samplers", 0) > 0, vulkan)

        if "DrawTest compute" in passes:
            check_lumas_passes(passes)
        check_mv_view(passes)
        check_call_options()
        check_actions()

        # What Draw's helpers wrote in their step
        rgba = texels("SanitizeRGBA's texture", view="registered:test_rgba")
        if rgba is not None:
            is_texel("SanitizeRGBA's broken texel", rgba[0, 1, 1], [0, 1, 1, 1])
            is_texel("SanitizeRGBA's others", rgba[0, 2:], np.ones((6, 8, 4)))
        alpha = texels("SanitizeAlpha's texture", view="registered:test_alpha")
        if alpha is not None:
            is_texel("SanitizeAlpha's broken texel", alpha[0, 1, 1], [np.nan, 1, 1, 1])
        for mip, value in ((1, 1.25), (2, 1.0625), (3, 1.015625)):
            chain = texels(f"mip {mip}", view="registered:test_mips", mip=mip)
            if chain is not None:
                check(f"mip {mip}'s size", chain.shape[1:3] == (8 >> mip, 8 >> mip), chain.shape)
                is_texel(f"mip {mip}'s first texel, without the broken one", chain[0, 0, 0], [1, 1, 1, value])
        karis = texels("KarisAverage's target", view="registered:test_karis")
        if karis is not None:
            is_texel("KarisAverage's bright texel", karis[0, 3, 3], [1.407407] * 3 + [1], 0.002)
            is_texel("KarisAverage's flat texel", karis[0, 0, 0], [1, 1, 1, 1])
        lut = texels("NormalizeLUT3D's target", view="registered:test_lut")
        if lut is not None:
            is_texel("the LUT's black", lut[0, 0, 0], [0, 0, 0, 0.5])
            is_texel("the LUT's white", lut[2, 2, 2], [1, 1, 1, 0.5])
            is_texel("a texel in its first row", lut[0, 0, 1], [0.5, 0.25, 0.25, 0.5])
        copied = texels("Copy's target", view="registered:test_copied")
        if copied is not None:
            is_texel("Copy's texels", [copied[0, 5, 5], copied[0, 60, 60]], [[0.125, 0.09375, 0.125, 0.0625], [0.0625] * 4])
        scaled = texels("Scale's target", view="registered:test_scaled")
        if scaled is not None:
            check("Scale's size", scaled.shape[1:3] == (32, 32), scaled.shape)
            is_texel("Scale's texels", [scaled[0, 2, 2], scaled[0, 30, 30]], [[0.125, 0.09375, 0.125, 0.0625], [0.0625] * 4])
        fails("a texture that isn't registered", "test_nothing", "read_resource", view="registered:test_nothing")
        fails("a texture that was never made", "test_never", "read_resource", view="registered:test_never")

        if MODE != "classic":  # Uploaded, then half written, on the queue without graphics
            output = texels("the texture of the queue without graphics", view="registered:test_async")
            if output is not None:
                is_texel("what its pass wrote", output[0, :, :32], np.broadcast_to([1, 0.75, 0.625, 1.5], (64, 32, 4)))
                is_texel("its initial data", output[0, :, 32:], np.ones((64, 32, 4)))

        log = read_log(FOLDER)
        reasons = {"in a query": "the game's render pass can't be left: the draw is in an occlusion query", "without graphics": "the command buffer is for a queue without graphics"}
        for name, reason in reasons.items():
            count = log.count(f'"DrawTest {name}" doesn\'t run, {reason}')
            check(f'the refused pass "{name}" is logged once', count == (0 if name == "without graphics" and MODE == "classic" else 1), count)
        for name in ("reads its target", "without a shader", "without an attachment", "without outputs", "without storage", "refused"):
            count = log.count(f'"DrawTest {name}" doesn\'t run')
            # From a pass whose subpasses don't preserve each other's target and from a secondary command buffer: two reasons
            check(f'the refused pass "{name}" is logged once per reason', count == (2 if name == "refused" else 1), count)
        check("the texture the device can't have is logged once", log.count('can\'t have Luma\'s texture "test_never"') == 1)
        # The module's patches of the app's shaders
        patches = {shader["hash"]: shader for shader in expect("the patches", "patch_state").get("shaders", [])}
        for shader in ("SaturatePS", "Unorm8PS", "BlendInputPS", "FloorPS", "AsyncPS"):
            with open(os.path.join(FOLDER, shader + ".spv"), "rb") as file:
                value = f"0x{zlib.crc32(file.read()):08X}"
            check(f"{shader}'s patch is listed", (patches.get(value) or {}).get("patched") and patches[value]["method"] == "callback", patches)
        check("the patch that isn't SPIR-V is logged", "isn't a SPIR-V module, it's ignored" in log)
        errors = expect("a full reload", "reload_shaders").get("compilation_errors")
        check("all of Core's programs and the test's compile", not errors, errors)
    check_app()


def clear_shader_cache():
    """The first start of an install: a 32 bit app draws while Luma's shaders compile"""
    if os.environ.get("LUMA_TEST_ARCH") == "x86":
        shutil.rmtree(os.path.join(FOLDER, "Luma", "Shaders", "Cache"), ignore_errors=True)


def get_file(value, stage):
    return os.path.join(FOLDER, "Luma", "Shaders", f"Test_{value}.{stage}_5_0.hlsl")


def remove_files():
    for file in os.listdir(os.path.join(FOLDER, "Luma", "Shaders")):
        if file.startswith("Test_"):
            os.remove(os.path.join(FOLDER, "Luma", "Shaders", file))


def reload_shaders(files):
    """The game's shaders replaced by these, by (the hash or the keys in the file's name, the stage), and by no others"""
    remove_files()
    for (value, stage), code in files.items():
        with open(get_file(value, stage), "w") as file:
            file.write(code)
    errors = expect("a reload", "reload_shaders").get("compilation_errors")
    check("the replaced shaders compile", not errors, errors)
    expect("frames with them", "wait_frames", frames=10)


def get_state(entry, **args):
    return expect(f"{entry['hash']}'s state", "shader_state", hash=entry["hash"], **args)


def check_key(entry, key):
    """Everything that shows a shader has its key"""
    listed = next((shader for shader in expect("the shaders", "shader_list", limit=1000).get("shaders", []) if shader["hash"] == entry["hash"]), {})
    traced = expect("a call's trace", "trace_get", index=entry["index"]).get("shaders", [])
    dump = expect("a dump", "dump_shader", hash=entry["hash"])
    check(f"{key} is in the list, the trace and the dump", entry.get("dxvk_key") == listed.get("dxvk_key") == dump.get("dxvk_key") == key and key in os.path.basename(dump.get("file", "")) and
          key in [shader.get("dxvk_key") for shader in traced], (entry, listed, traced, dump))


def check_refused(entry, key, code, reason):
    """A replacement that asks for what the game's shader doesn't have: the game's runs"""
    reload_shaders({(key, "ps"): code})
    error = (get_state(entry).get("custom_shader") or {}).get("binding_error") or ""
    check(f"why it isn't bound: {reason}", reason in error, error)


def get_d3d9_environment(**more):
    """d3d9amd: with the driver ID of AMD's, by which DXVK 3 pushes the addresses of the constants, and without VK_EXT_multi_draw, which AMD's doesn't have.
    PresentLayer.cpp tells what that changes in DXVK. It tests the form of the shaders, not the card."""
    layer = {"VK_INSTANCE_LAYERS": "VK_LAYER_LUMA_present", "LUMA_LAYER_AMD_DRIVER": "1", "LUMA_LAYER_NO_MULTI_DRAW": "1"} if MODE == "d3d9amd" else {}
    return get_dxvk_environment(GPU, FOLDER, **layer, **more)


def automatic(environment, **more):
    """As a mod runs, whose events tell if DXVK gets its descriptor heaps. DXVK is asked for its buffer too: on AMD, which has no heaps, it takes neither by itself."""
    return {name: value for name, value in environment.items() if name != "LUMA_TEST_DXVK_CHOICE"} | {"DXVK_CONFIG": "dxvk.enableDescriptorBuffer=True"} | more


def check_callback(command, key, environment, wanted):
    """A callback and a name that the module gives a shader by its key, from the first frame on"""
    with running(command, cwd=FOLDER, env=automatic(environment, LUMA_TEST_KEY=key)):
        call("wait_frames", frames=30)
        check_dxvk_sets(True)
        calls = [entry for entry in list_calls() if entry.get("dxvk_key") == key]
        check("a draw callback by the key skips the draw, and a name by it names it", len(calls) == 1 and calls[0].get("outcome") == "skipped" and calls[0].get("name") == "ByKey", calls)
        told = re.findall(r"ByKey: (.*)", read_log(FOLDER))
        check("the callback reads D3D's registers", told == [wanted], told)
        if "false" in wanted:
            errors = (expect("the status", "status").get("vulkan") or {}).get("dxvk_constant_errors") or {}
            check("the status tells why it can't", errors.get("failed_reads", 0) > 0 and "it doesn't read c5" in errors.get("last", ""), errors)
            check("and the log, once", read_log(FOLDER).count("it doesn't read c5") == 1)
    model = get_binding_model(check_dxvk_log(FOLDER))
    check("DXVK has no descriptor heap or buffer", model == "Legacy", model)


def check_dxvk_sets(wanted):
    check("the status tells if DXVK binds through sets", (expect("the status", "status").get("vulkan") or {}).get("dxvk_sets") is wanted)
    check("and the log, once", read_log(FOLDER).count("Vulkan: DXVK binds " + ("through" if wanted else "as")) == 1)


def check_constants():
    """What a draw's callback reads of its constants, against what the game set for it, for more frames than DXVK's memory for them lasts"""
    print("  the constants of every draw:")
    environment = automatic(get_d3d9_environment(), LUMA_TEST_CONSTANTS="1", LUMA_TEST_UNPATCHED="1")
    run_app([os.path.join(FOLDER, "Dxvk9Test.exe"), MODULE, "constants", "5000"], cwd=FOLDER, env=environment)


def find_vertex_shader(entry):
    """What a draw's vertex shader has"""
    shaders = expect("the draw's shaders", "trace_get", index=entry["index"]).get("shaders", [])
    vertex = next((shader for shader in shaders if (shader.get("dxvk_key") or "").lower().startswith("vs")), None)
    return vertex if check("the vertex shader's key", vertex, shaders) else {}


def check_indexed():
    """Vertex shaders that index their constants, or have bools too, and a replacement of one by its key"""
    replacement = ("cbuffer Constants : register(b0) { float4 rows[235] : packoffset(c0); }\n"
                   "void main(float4 position : POSITION, float2 uv : TEXCOORD0, out float4 out_position : SV_Position, out float4 tint : TEXCOORD1)\n"
                   "{\n   out_position = position;\n   tint = float4(rows[232 + int(position.z * 4.0)].z, rows[7].z, rows[int(position.z * 4.0)].z, 1.0);\n}\n")
    application = os.path.join(FOLDER, "Dxvk9Test.exe")
    print("  indexed constants:")
    with running([application, MODULE, "indexed"], cwd=FOLDER, env=get_d3d9_environment()):
        wait_for_shaders(FOLDER)
        wait_for_pipelines()
        scene = next((entry for entry in list_calls() if entry.get("hash")), None)
        if not check("the scene draw", scene):
            return
        read("the scene draw's color", [1, 0.5 * 0.5, 233 / 256 * 0.25], tolerance=0.002, hash=scene["hash"])
        vertex = find_vertex_shader(scene)
        if not vertex:
            return
        state = get_state(vertex)
        check("its constants, all from c0 on", re.match(r"c0 to c(23[4-9]|2[45][0-9])$", state.get("dxvk_constants", "")) and not state.get("dxvk_constants_error"), state)
        state = get_state(scene)
        check("the pixel shader's, beside a bool", state.get("dxvk_constants", "").startswith("c0 to" if MODE == "d3d9old" else "c5") and not state.get("dxvk_constants_error"), state)
        reload_shaders({(vertex["dxvk_key"], "vs"): replacement})
        error = (get_state(vertex).get("custom_shader") or {}).get("binding_error")
        check("the replacement is bound", not error, error)
        read("the color of the shader replaced by its key", [234 / 256, 7 / 256 * 0.5, 2 / 256 * 0.25], tolerance=0.0005, hash=scene["hash"])
        reload_shaders({})
        check("nothing is told of constants that aren't found", not (expect("the status", "status").get("vulkan") or {}).get("dxvk_constant_errors"))
    print("  the same with software vertex processing, and a bool in a vertex shader:")
    with running([application, MODULE, "software"], cwd=FOLDER, env=get_d3d9_environment()):
        wait_for_shaders(FOLDER)
        wait_for_pipelines()
        calls = [entry for entry in list_calls() if entry.get("hash")]
        if not check("the game's draws", len(calls) >= 2, calls):
            return
        read("the scene draw's color", [1, 0.5 * 0.5, 5 / 256 * 0.25], tolerance=0.0005, hash=calls[0]["hash"])
        flips, indexes = find_vertex_shader(calls[0]), find_vertex_shader(calls[1])
        if not flips or not indexes:
            return
        state = get_state(indexes)
        check("the indexed constants, all from c0 on", state.get("dxvk_constants", "").startswith("c0 to") and not state.get("dxvk_constants_error"), state)
        reload_shaders({(indexes["dxvk_key"], "vs"): replacement})
        error = (get_state(indexes).get("custom_shader") or {}).get("binding_error") or ""
        # DXVK 3 gives them to AMD's driver in memory, 2 in a uniform buffer, which has no limit of 64 KB there
        fits = GPU == "amd" or MODE == "d3d9amd"
        check("a replacement can have them" if fits else "a replacement can't have them in a storage buffer: they are too many for a uniform one",
              not error if fits else "in a storage buffer" in error, error)
        reload_shaders({(flips["dxvk_key"], "vs"): replacement})
        state, errors = get_state(flips), (expect("the status", "status").get("vulkan") or {}).get("dxvk_constant_errors") or {}
        if MODE == "d3d9old":  # Its bools are in a buffer of their own
            check("the constants beside a bool", state.get("dxvk_constants", "").startswith("c0 to") and not errors, (state, errors))
            return
        reason = "in one array with the integers and bools"
        check("why the constants beside a bool aren't found: the shader's state", reason in (state.get("dxvk_constants_error") or ""), state)
        check("the status", errors.get("shaders", 0) >= 1 and reason in errors.get("last", ""), errors)
        check("the log, once", read_log(FOLDER).count("float constants of D3D9's can't be found") == 1)
        check("a replacement isn't bound for the same reason", reason in ((state.get("custom_shader") or {}).get("binding_error") or ""), state)
        reload_shaders({})


def check_dxvk_choice(command, environment):
    """A module that runs no code at the game's draws leaves DXVK its heaps"""
    with running(command, cwd=FOLDER, env=automatic(environment, LUMA_TEST_READBACK="off", LUMA_TEST_UNPATCHED="1")):
        call("wait_frames", frames=5)
        check_dxvk_sets(False)
    model = get_binding_model(check_dxvk_log(FOLDER))
    check("DXVK has its descriptor heap or buffer", model == ("Descriptor heap" if GPU == "nvidia" and MODE not in ("d3d9old", "d3d9amd") else "Descriptor buffer"), model)


def check_dxvk_keys(fill, scene, final):
    """Replaced shaders named by DXVK's keys, with D3D11's registers"""
    keys = [get_state(entry).get("dxvk_key") or "" for entry in (fill, scene, final)]
    if not check("the shaders' keys", all(re.fullmatch(stage + r"\.[0-9a-f]{32}", key) for stage, key in zip(("cs", "fs", "fs"), keys)) and len(set(keys)) == 3, keys):
        return
    constants = "cbuffer Scene : register(b0) { float4 color; float4 scale; }\n"
    reload_shaders({
        (keys[0], "cs"): """[[vk::image_format("rgba16f")]] RWTexture2D<float4> target : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { target[id.xy] = float4(id.yx, 3.0, 2.0); }
""",
        (keys[1], "ps"): constants + "float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return color.bgra * scale.x * (uv.x < 0.5 ? 1.0 : 2.0); }\n",
        # Mirrored, with a cbuffer of Luma's
        (keys[2], "ps"): '#include "Includes/Core/Common.hlsl"\nTexture2D<float4> source : register(t1);\nSamplerState source_sampler : register(s2);\n' + constants +
                         "float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return source.Sample(source_sampler, float2(1.0 - uv.x, uv.y)) * scale.y * (LumaSettings.SwapchainSize.x / 640.0); }\n"})
    calls = {entry.get("dxvk_key"): entry for entry in list_calls() if entry.get("hash")}
    if not check("the calls by their keys", all(key in calls for key in keys), calls):
        return
    for key in keys:
        check_key(calls[key], key)
        check(f"{key}'s replacement runs", calls[key].get("variant") == "file", (calls[key], get_state(calls[key])))
    uav = (expect("the compute call", "trace_get", index=calls[keys[0]]["index"]).get("uavs") or [{}])[0]
    output = texels("the dispatch replaced by its key", hash=calls[keys[0]]["hash"], view="uav", slot=uav.get("slot"), space=uav.get("space", 0))
    if output is not None:
        is_texel("its texel", output[0, 7, 5], [7, 5, 3, 2])
    scene, final = calls[keys[1]], calls[keys[2]]
    read("the scene draw replaced by its key, left", [0.125, 0.25, 0.5], hash=scene["hash"], x=0)
    read("the scene draw replaced by its key, right", [0.25, 0.5, 1], hash=scene["hash"], x=639)
    read("the final draw replaced by its key, left", [0.125, 0.25, 0.5], tolerance=0.003, hash=final["hash"], x=0)
    read("the final draw replaced by its key, right", [0.0625, 0.125, 0.25], tolerance=0.003, hash=final["hash"], x=639)
    check_refused(final, keys[2], "Texture2D<float4> source : register(t5);\nfloat4 main() : SV_Target0 { return source.Load(int3(0, 0, 0)); }\n", "t5")
    read("the final draw with the game's shader", [0.25, 0.125, 0.0625], tolerance=0.003, hash=final["hash"], x=0)


def check_dxvk_textures(fill, scene, final, uav):
    """Replaced shaders that read Luma's textures and static samplers: a dispatch, a draw without resources of the game's and one with a texture of its"""
    srv = (expect("the final draw", "trace_get", index=final["index"]).get("srvs") or [{}])[0]
    if not check("the game's resources", "slot" in uav and "slot" in srv, (uav, srv)):
        return
    declarations = """#include "Includes/Core/Common.hlsl"
#include "Includes/Core/Samplers.hlsl"
Texture2D<float4> test_file : register(t114, LUMA_TEXTURE_SPACE); // Its columns are 0 to 3 in red
Texture2D<float4> test_never : register(t115, LUMA_TEXTURE_SPACE);
#define READ(name, x) test_file.SampleLevel(name, float2(x, 0.5), 0).r
"""
    replacements = {
        (fill["hash"], "cs"): f"""[[vk::binding({uav["slot"]}, {uav.get("space", 0)})]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> target : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {{ target[id.xy] = float4(id.xy, READ(LumaPointClampSampler, 1.2), test_never.Load(int3(0, 0, 0)).r + 2.0); }}
""",
        (scene["hash"], "ps"): "float4 main() : SV_Target0 { return float4(READ(LumaPointWrapSampler, 1.2) + 0.25, READ(LumaLinearWrapSampler, 1.2) + 0.2, READ(LumaLinearClampSampler, 0.45) - 0.55, 1.0); }\n",
        # No texture of Luma's
        (final["hash"], "ps"): f"""[[vk::binding({srv["slot"]}, {srv.get("space", 0)})]] Texture2D<float4> source : register(t0);
float4 main(float4 position : SV_Position) : SV_Target0 {{ return source.SampleLevel(LumaPointClampSampler, position.xy / float2(640.0, 360.0), 0); }}
"""}
    for (value, stage), code in replacements.items():
        with open(os.path.join(FOLDER, "Luma", "Shaders", f"Test_{value}.{stage}_5_0.hlsl"), "w") as file:
            file.write(declarations + code)
    errors = expect("a reload", "reload_shaders").get("compilation_errors")
    check("the replaced shaders compile", not errors, errors)
    expect("frames with them", "wait_frames", frames=10)
    output = texels("the replaced dispatch", hash=fill["hash"], view="uav", slot=uav["slot"], space=uav.get("space", 0))
    if output is not None:
        is_texel("the replaced dispatch's texel", output[0, 7, 5], [5, 7, 3, 2])
    wanted = [0.25, 0.5, 0.75]
    read("the replaced scene draw", wanted, tolerance=0.02, hash=scene["hash"])
    read("the replaced final draw", wanted, tolerance=0.02, hash=final["hash"])
    file = texels("Luma's texture of the replaced draw", hash=scene["hash"], view="srv", slot=114, space=7)
    if file is not None:
        is_texel("its texels", file[0, 0, :, 0], [0, 1, 2, 3])

    calls = {entry["hash"]: entry["index"] for entry in list_calls() if entry.get("hash")}
    # (the register in Luma's set, the texture's name) and (the static sampler's register, its addressing)
    for name, entry, textures, samplers in (("the dispatch", fill, [[114, "test_file"], [115, "test_never"]], [[32, "clamp"]]),
                                            ("the scene draw", scene, [[114, "test_file"]], [[33, "clamp"], [34, "wrap"], [36, "wrap"]]), ("the final draw", final, [], [[32, "clamp"]])):
        details = expect(f"{name}'s trace", "trace_get", index=calls.get(entry["hash"]))
        found = [[view["slot"], view.get("debug_name")] for view in details.get("srvs", []) if view.get("space") == 7]
        check(f"{name}'s trace has Luma's textures", len(found) == len(textures) and all(slot == wanted_slot and wanted_name in str(what) for (slot, what), (wanted_slot, wanted_name) in zip(sorted(found), textures)), details.get("srvs"))
        found = [[sampler["slot"], str(sampler).lower()] for sampler in details.get("samplers", []) if sampler.get("space") == 7]
        check(f"{name}'s trace has the static samplers", [slot for slot, _ in found] == [slot for slot, _ in samplers] and all(mode in text for (_, text), (_, mode) in zip(found, samplers)), details.get("samplers"))
        check(f"{name}'s trace has the replaced shader", any(shader.get("variant") == "file" for shader in details.get("shaders", [])), details.get("shaders"))
    vulkan = expect("the descriptors' status", "status").get("vulkan") or {}
    tails = {key: value for key, value in vulkan.items() if "heap" in key}
    if MODE == "heap":
        check("both of DXVK's heaps have room for Luma's descriptors", vulkan.get("heap_tails", 0) >= 2 and not vulkan.get("heaps_without_tail") and not vulkan.get("heap_tail_refusals"), tails)
    else:
        check("no heap is made larger", not vulkan.get("heap_tails"), tails)


DXP = os.path.join(os.environ.get("LumaDxpDir", ""), "x64", "Release", "bin", "dxp.exe")
SHADERS_WITH_RECIPES = ("RecipesClampedPS", "RecipesCallbackPS", "RecipesResourcesPS", "RecipesUnknownPS", "RecipesOutputPS", "RecipesStoredPS", "RecipesGatherPS", "RecipesRefusedPS", "RecipesCalls")
SCALE, RESOURCES, UNKNOWN, BROKEN, OUTPUT, STORED, GATHER, REFUSED = (f"SPIRV/PS/{name}.recipe.yml" for name in ("scale", "resources", "unknown", "broken", "output", "stored", "gather", "refused"))
UNCLAMP = "Global/SPIRV/PS/remove_output_saturate.recipe.yml"
# At the first texel, whose color is (0.5, 0.25, 1, 2)
GAMES_TEXELS = {"RecipesClampedPS": (1, 0.75, 1, 1), "RecipesCallbackPS": (1.5, 0.75, 3, 6), "RecipesResourcesPS": (2.5, 1.25, 5, 10), "RecipesUnknownPS": (3.5, 1.75, 7, 14),
                "RecipesOutputPS": (4.5, 2.25, 9, 18), "RecipesStoredPS": (5.5, 2.75, 11, 22), "RecipesGatherPS": (6.5, 3.25, 13, 26), "RecipesRefusedPS": (7.5, 3.75, 15, 30), "RecipesCalls": (1, 0.75, 1, 1)}
# With OUTPUT, STORED, GATHER and REFUSED
NEWER_TEXELS = {"RecipesOutputPS": (2.25, 1.125, 4.5, 18), "RecipesStoredPS": (5.5, 2.75, 11, 0.25), "RecipesGatherPS": (1, 2, 2, 1)}


def get_recipe_file(identity):
    """`identity` as in Luma's settings"""
    is_global = identity.startswith("Global/")
    return os.path.join(FOLDER, "Luma", *(["Global"] if is_global else []), "Recipes", *identity.removeprefix("Global/").split("/"))


def is_valid(module):
    result = subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", "spirv-val.exe"), "--target-env", "vulkan1.4", module], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return check(f"{os.path.basename(module)} is valid SPIR-V", result.returncode == 0, result.stdout)


def patch_offline(module, recipes):
    """Whether what the recipes make of the module is valid, one after another as Luma runs them, and which of them change it. Before a driver gets any of it."""
    changing = []
    for recipe in recipes:
        output = os.path.join(FOLDER, f"{os.path.splitext(os.path.basename(module))[0]}_{os.path.basename(recipe).split('.')[0]}.patched.spv")
        result = subprocess.run([DXP, "spirv", "patch", get_recipe_file(recipe), module, output], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if not check(f"{recipe} runs on {os.path.basename(module)}", result.returncode == 0, result.stdout) or not is_valid(output):
            return False, changing
        with open(module, "rb") as before, open(output, "rb") as after:
            if before.read() != after.read():
                changing.append(recipe)
        module = output
    return True, changing


def parse_texels(line):
    return {name: tuple(float(value) for value in values.split(",")) for name, values in (shader.split("=") for shader in line.split()[1:])}


def get_wrong_texels(found, game=GAMES_TEXELS, **changed):
    """What isn't as the game's, but for these"""
    return {name: (found.get(name), wanted) for name, wanted in (game | changed).items() if not np.allclose(found.get(name) or np.nan, wanted, atol=0.001, rtol=0)}


def are_texels(what, found, game=GAMES_TEXELS, **changed):
    wrong = get_wrong_texels(found, game, **changed)
    return check(what, not wrong, f"found and wanted: {wrong}")


def ask_texels(before=0):
    """Those of the app's next frame, or the first ones"""
    lines = [line for line in app_log if line.startswith("texels")]
    count = len(lines)
    if before:
        call("wait_frames", frames=3)
        tell("t")
    deadline = time.time() + 30
    while len(lines) < count + bool(before) and time.time() < deadline:
        time.sleep(0.01)
        lines = [line for line in app_log if line.startswith("texels")]
    return parse_texels(lines[-1 if before else 0]) if lines else {}


def expect_texels(what, **changed):
    """In one of the next frames: the driver compiles the pipelines of a finished patch while the app draws"""
    deadline = time.time() + 10
    while get_wrong_texels(found := ask_texels(1), **changed) and time.time() < deadline:
        time.sleep(0.05)
    return are_texels(what, found, **changed)


def read_soon(name, wanted, tolerance, x, **args):
    """As expect_texels, of a draw's target: the last read is the one that counts"""
    deadline = time.time() + 10
    while time.time() < deadline:
        found = Harness.try_call("read_resource", preview=False, **args)
        if found.get("ok") and np.abs(Harness.luma.load_readback(found["path"])[0][0, :, x, :len(wanted)] - np.array(wanted)).max() <= tolerance:
            break
        time.sleep(0.05)
    read(name, wanted, tolerance=tolerance, x=x, **args)


def set_recipe(identity, **args):
    return expect(f"{identity.split('/')[-1]}: {args}", "set_recipe", identity=identity, **args)


def get_patch(state, shader):
    with open(os.path.join(FOLDER, shader + ".spv"), "rb") as file:
        value = f"0x{zlib.crc32(file.read()):08X}"
    return next((patch for patch in state.get("shaders", []) if patch["hash"] == value), {})


def start_recipes(settings, mode="async"):
    os.makedirs(os.path.join(FOLDER, "Luma"), exist_ok=True)
    set_output(FOLDER, "SDR", settings)
    return running([os.path.join(FOLDER, "RecipesTest.exe"), GPU, MODULE, "objects" if MODE == "recipesobjects" else "pipelines"], cwd=FOLDER, env=dict(VALIDATED, LUMA_TEST_RECIPES=mode))


def check_recipes():
    """RecipesTest.exe's shaders with recipes that change while it runs, from the cache, before the first draw, and beside a callback"""
    for shader in SHADERS_WITH_RECIPES:
        valid, changing = patch_offline(os.path.join(FOLDER, shader + ".spv"), [UNCLAMP, RESOURCES, SCALE, OUTPUT, STORED, GATHER, REFUSED, UNKNOWN])
        wanted = {"RecipesClampedPS": [UNCLAMP, SCALE], "RecipesCallbackPS": [SCALE], "RecipesResourcesPS": [RESOURCES], "RecipesUnknownPS": [UNKNOWN],
                  "RecipesOutputPS": [OUTPUT], "RecipesStoredPS": [STORED], "RecipesGatherPS": [GATHER], "RecipesRefusedPS": [REFUSED], "RecipesCalls": [UNCLAMP, SCALE]}[shader]
        if not check(f"{shader} is changed by its recipes", valid and changing == wanted, changing):
            return
    with open(get_recipe_file(BROKEN), "w") as file:
        file.write("version: 1\nsteps:\n  - kind: apply_rule\n    name: broken\n    rule: { match: { opcode: NoSuchInstruction } }\n")
    dumps = os.path.join(FOLDER, "Luma", "Shaders", "Dump")
    shutil.rmtree(dumps, ignore_errors=True)

    print("  recipes that change while the app runs:")
    with start_recipes("[Development.Shaders]\nDump = true\n"):
        are_texels("the first frame without recipes", ask_texels())
        state = expect("the patches", "patch_state")
        recipes = {recipe["identity"]: recipe for recipe in state.get("recipes", [])}
        check("Vulkan's recipes are listed, with the global one", set(recipes) == {SCALE, RESOURCES, UNKNOWN, BROKEN, OUTPUT, STORED, GATHER, REFUSED, UNCLAMP} and all(recipe["shader_model"] == "SPIRV" and recipe.get("stage") == "PS" for recipe in recipes.values()), recipes)
        check("the broken one says why", "NoSuchInstruction" in recipes.get(BROKEN, {}).get("error", "") and state.get("broken_recipes") == 1, recipes.get(BROKEN))
        # What's refused changes nothing: a wrong name, value, or none, beside a right switch
        for problem, args in (("has no env 'nothing'", {"env": "nothing", "value": "1"}), ("'text' isn't a", {"env": "strength", "value": "text"}), ("'env' takes a 'value'", {"env": "strength"})):
            fails(f"a recipe on, with {args}", problem, "set_recipe", identity=SCALE, enabled=True, **args)
            found = next((recipe for recipe in expect("the patches after it", "patch_state").get("recipes", []) if recipe["identity"] == SCALE), {})
            check("the recipe is still off", found.get("enabled") is False, found)
        set_recipe(SCALE, enabled=True)
        expect_texels("a recipe on", RecipesClampedPS=(1, 1, 1, 1), RecipesCallbackPS=(2.5, 1.25, 5, 10), RecipesCalls=(1, 1, 1, 1))
        set_recipe(UNCLAMP, enabled=True)
        expect_texels("the global one before it, with the alpha still clamped", RecipesClampedPS=(2.5, 1.25, 5, 1), RecipesCallbackPS=(2.5, 1.25, 5, 10), RecipesCalls=(2.5, 1.25, 5, 1))
        state = set_recipe(SCALE, env="strength", value="3.5")
        scaled = dict(RecipesClampedPS=(1.75, 0.875, 3.5, 1), RecipesCallbackPS=(1.75, 0.875, 3.5, 7), RecipesCalls=(1.75, 0.875, 3.5, 1))
        expect_texels("another value of its env", **scaled)
        patch = get_patch(state, "RecipesClampedPS")
        check("a shader's patch has its recipes in their order", patch.get("patched") and patch.get("method") == "recipe" and patch.get("recipes") == [UNCLAMP, SCALE], patch)
        state = set_recipe(RESOURCES, enabled=True)
        resources = dict(scaled, RecipesResourcesPS=(160, 3, 0.375, 10))
        expect_texels("Luma's cbuffer, a texture and a sampler of its", **resources)
        patch = get_patch(state, "RecipesResourcesPS")
        bindings = sorted((binding["handle"], binding["kind"], binding["space"], binding["slot"], binding["resolved"]) for binding in patch.get("bindings", []))
        check("they are listed", bindings == [("LumaSettings", "cbuffer", 7, 13, True), ("point_clamp", "sampler", 7, 32, True), ("test_file", "texture", 7, 114, True)], patch)
        state = set_recipe(RESOURCES, env="texture_binding", value="50")
        expect_texels("one at a binding that isn't Luma's: the game's shader", **scaled)
        check("why", 'texture "test_file" is at t50 space7' in get_patch(state, "RecipesResourcesPS").get("error", ""), get_patch(state, "RecipesResourcesPS"))
        set_recipe(RESOURCES, env="texture_binding", reset=True)
        state = set_recipe(UNKNOWN, enabled=True)
        expect_texels("a texture that isn't Luma's: the game's shader", **resources)
        check("why", 'No texture named "nothing_of_lumas"' in get_patch(state, "RecipesUnknownPS").get("error", ""), get_patch(state, "RecipesUnknownPS"))
        set_recipe(UNKNOWN, enabled=False)
        for recipe in (OUTPUT, STORED, GATHER, REFUSED):
            state = set_recipe(recipe, enabled=True)
        expect_texels("an output written at the end, one after the shader's write, and a gather. The game's shader for what the device can't", **resources, **NEWER_TEXELS)
        check("why", "capability MinLod, which the game's device doesn't have (shaderResourceMinLod)" in get_patch(state, "RecipesRefusedPS").get("error", ""), get_patch(state, "RecipesRefusedPS"))
        for recipe in (OUTPUT, STORED, GATHER, REFUSED):
            set_recipe(recipe, enabled=False)

        expect("an unload", "reload_patches", unload=True)
        expect_texels("the game's shaders after it")
        # Saved for the next load, there's no job to wait for
        set_recipe(UNKNOWN, enabled=True)
        set_recipe(UNKNOWN, enabled=False)
        with open(get_recipe_file(BROKEN), "w") as file:
            file.write("version: 1\nsteps:\n  - kind: apply_rule\n    name: seventh\n    rule:\n      match: { opcode: FMul, capture: product, operands: [{ capture: color }, { constant: 7 }] }\n"
                       "      emit: [{ capture: color, replace_captured: product }]\n    required: false\n")
        with open(get_recipe_file(SCALE)) as file:
            scale = file.read()
        with open(get_recipe_file(SCALE), "w") as file:
            file.write(scale + "  - kind: nothing\n")
        if patch_offline(os.path.join(FOLDER, "RecipesUnknownPS.spv"), [BROKEN])[0]:
            expect("a reload", "reload_patches")
            expect_texels("the repaired recipe, and none of the one that broke", RecipesClampedPS=(1.5, 0.75, 3, 1), RecipesCalls=(1.5, 0.75, 3, 1), RecipesResourcesPS=(160, 3, 0.375, 10), RecipesUnknownPS=(0.5, 0.25, 1, 2))
        with open(get_recipe_file(SCALE), "w") as file:
            file.write(scale)
        os.remove(get_recipe_file(BROKEN))
        state = expect("another reload", "reload_patches")
        expect_texels("the first recipes again", **resources)
        reports = expect("a shader's report", "patch_state", hash=get_patch(expect("the patches", "patch_state"), "RecipesClampedPS").get("hash")).get("shaders", [{}])
        check("the last job took it from the cache", reports[0].get("cached"), reports)
    check_app_log()
    patched = [file for file in os.listdir(dumps) if ".patched." in file] if os.path.isdir(dumps) else []
    check("the patched shaders were dumped", len(patched) == 8 and all(file.endswith(".ps_spirv.spv") for file in patched), patched)
    for file in patched:
        is_valid(os.path.join(dumps, file))

    print("  a second start, the recipes that scale and that write an output before the first draw:")
    enabled = "".join(f'[Recipes."{identity}"]\nEnabled = true\n{more}' for identity, more in ((SCALE, "strength = 3.5\n"), *((recipe, "") for recipe in (UNCLAMP, RESOURCES, OUTPUT, STORED, GATHER, REFUSED))))
    resources |= NEWER_TEXELS
    with start_recipes(enabled, "sync"):
        are_texels("its first frame", ask_texels(), RecipesClampedPS=(1, 0.875, 1, 1), RecipesCallbackPS=(1.75, 0.875, 3.5, 7), RecipesCalls=(1, 0.875, 1, 1), RecipesOutputPS=NEWER_TEXELS["RecipesOutputPS"])
        expect_texels("the whole chain after it", **resources)
        state = expect("the patches", "patch_state")
        check("the chain came from the cache", all(get_patch(state, shader).get("cached") for shader in SHADERS_WITH_RECIPES[:3]), state.get("shaders"))
        refused = get_patch(state, "RecipesRefusedPS")
        check("what the device can't is refused from the cache too", refused.get("cached") and "MinLod" in refused.get("error", "") and not refused.get("patched"), refused)
    check_app_log()

    print("  beside a callback:")
    with start_recipes(enabled, "callback"):
        ask_texels()
        expect_texels("the callback's shader has no recipe", **dict(resources, RecipesCallbackPS=(1, 0.75, 1, 1)))
        check("it's listed", get_patch(expect("the patches", "patch_state"), "RecipesCallbackPS").get("method") == "callback", "")
    check_app_log()
    if MODE == "recipes" and not SPLITS:
        check_recipes_d3d11()


def check_recipes_d3d11():
    """The module has both APIs: the global recipe has one name, and each API gets its own file of it"""
    print("  D3D11 beside Vulkan, on the software device:")
    set_output(FOLDER, "SDR")
    with running([os.path.join(FOLDER, "RecipesD3D11Test.exe"), MODULE], cwd=FOLDER, env=dict(os.environ, LUMA_TEST_RECIPES="async")):
        game = {"ClampedPS": (1, 0.75, 1, 1)}
        are_texels("its first frame", ask_texels(), game)
        recipes = {recipe["identity"]: recipe["shader_model"] for recipe in expect("the patches", "patch_state").get("recipes", [])}
        own = UNCLAMP.replace("SPIRV", "SM5")
        check("both files are listed", recipes.get(own) == "SM5" and recipes.get(UNCLAMP) == "SPIRV", recipes)
        set_recipe(UNCLAMP, enabled=True)
        are_texels("Vulkan's changes nothing", ask_texels(1), game)
        set_recipe(own, enabled=True)
        are_texels("its own does", ask_texels(1), {"ClampedPS": (1.5, 0.75, 3, 1)})
    check_app_log()


def check_app_log():
    """What the app says of the start that ended, whose lines the next one doesn't need"""
    check("the app's own checks", "0 failures\n" in app_log, app_log[-20:])
    app_log.clear()


def check_recipes_publishing():
    """In a released mod, whose pipelines are only followed when it has recipes for Vulkan"""
    def run(name, settings, **changed):
        set_output(FOLDER, "SDR", settings)
        with subprocess.Popen([os.path.join(FOLDER, "RecipesTest.exe"), GPU, MODULE, "pipelines"], cwd=FOLDER, env=dict(VALIDATED, LUMA_TEST_RECIPES="async"), stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0) as app:
            timer = threading.Timer(60, app.kill)
            timer.start()
            found, end = {}, time.time() + 20
            with contextlib.suppress(OSError):  # It ended
                for asked in range(100000):
                    line = next((line.decode() for line in app.stdout if line.startswith((b"texels", b"FAILED"))), "FAILED")
                    if line.startswith("FAILED"):
                        break
                    found = parse_texels(line)
                    if time.time() > end or asked > 60 and all(np.allclose(found[shader], wanted, atol=0.001) for shader, wanted in (GAMES_TEXELS | changed).items()):
                        break
                    app.stdin.write(b"t")
            app.stdin.close()
            rest = app.stdout.read().decode(errors="replace")
            timer.cancel()
        are_texels(name, found, **changed)
        check("the app's own checks", app.returncode == 0 and "\n0 failures" in "\n" + rest, rest)

    if not all(patch_offline(os.path.join(FOLDER, shader + ".spv"), [UNCLAMP, RESOURCES, SCALE, OUTPUT, STORED, GATHER, REFUSED])[0] for shader in SHADERS_WITH_RECIPES):
        return
    run("no recipe is on", "")
    run("the recipes that the settings have on", "".join(f'[Recipes."{identity}"]\nEnabled = true\n' for identity in (SCALE, UNCLAMP, RESOURCES, OUTPUT, STORED, GATHER, REFUSED)),
        RecipesClampedPS=(2.5, 1.25, 5, 1), RecipesCallbackPS=(2.5, 1.25, 5, 10), RecipesCalls=(2.5, 1.25, 5, 1), RecipesResourcesPS=(160, 3, 0.375, 10), **NEWER_TEXELS)


def check_dxvk_recipe(final):
    """A recipe with Luma's cbuffer on the shaders that DXVK made of FinalPS: the pipelines linked from libraries have other code than the optimized ones"""
    if not os.path.exists(DXP):
        return skip("a recipe on DXVK's shaders, LumaDxpDir isn't set")
    remove_files()
    expect("a reload without replaced shaders", "reload_shaders")
    identity = "SPIRV/PS/dxvk.recipe.yml"
    os.makedirs(os.path.dirname(get_recipe_file(identity)), exist_ok=True)
    with open(get_recipe_file(identity), "w") as file:
        file.write("""version: 1
env:
  LUMA_SPACE: 7
meta:
  name: DXVK
  default_enabled: false
steps:
  - kind: apply_rule
    name: find
    rule:
      match: { opcode: Select, operands: [{}, {}, { opcode: FMul, operands: [{ opcode: ImageSampleExplicitLod }, {}] }], feeds: { output: 0, components: xyz } }
  - kind: add_resource
    name: add
    cbuffers:
      - { handle: LumaSettings, set: LUMA_SPACE, binding: 13, type: Settings, fields: [{ name: size, type: F32, width: 2 }] }
  - kind: apply_rule
    name: scale
    match_mode: match_all
    rule:
      match: { opcode: Select, capture: color, operands: [{}, {}, { opcode: FMul, operands: [{ opcode: ImageSampleExplicitLod }, {}] }], feeds: { output: 0, components: xyz } }
      emit:
        - { name: factor, opcode: FMul, operands: [{ cbuffer_field: { handle: LumaSettings, field: size }, components: x }, { constant: 0.00078125 }] }
        - { opcode: FMul, operands: [{ capture: color }, { capture: factor }], replace_captured: color }
""")
    try:
        changed = []
        for shader in expect("the shaders", "shader_list", include_unloaded=True, limit=1000).get("shaders", []):
            if shader["stage"] != "PS":
                continue
            dump = expect(f"{shader['hash']}'s dump", "dump_shader", hash=shader["hash"]).get("file")
            valid, changing = patch_offline(dump, [identity])
            if not valid:
                return
            changed += [shader["hash"]] if changing else []
        check("it fits FinalPS", final["hash"] in changed, changed)
        expect("a reload", "reload_patches")
        read("the final draw before the recipe is on", [0.25, 0.125, 0.0625], tolerance=0.003, hash=final["hash"], x=0)
        state = set_recipe(identity, enabled=True)
        read_soon("the final draw with it", [0.125, 0.0625, 0.03125], tolerance=0.003, hash=final["hash"], x=0)
        patched = {patch["hash"]: patch for patch in state.get("shaders", [])}
        check("the patch is listed", patched.get(final["hash"], {}).get("patched"), patched)
        set_recipe(identity, enabled=False)
        read_soon("the final draw without it again", [0.25, 0.125, 0.0625], tolerance=0.003, hash=final["hash"], x=0)
    finally:
        os.remove(get_recipe_file(identity))


def check_dxvk():
    """The app of VulkanCaptureTest, with passes before each of its calls: they must draw as without"""
    options = f"dxvk.enableDescriptorHeap={MODE == 'heap'};dxvk.enableDescriptorBuffer={MODE == 'buffer'}"
    set_output(FOLDER, "SDR")
    environment = get_dxvk_environment(GPU, FOLDER, DXVK_CONFIG=options)
    # DXVK's optimized pipelines come one by one, seconds apart, as on a busy PC: what is read below has to wait for all that is drawn with
    slow = {"VK_INSTANCE_LAYERS": "VK_LAYER_LUMA_present", "LUMA_TEST_SLOW_PIPELINES": "2000"} if MODE == "sets" else {}
    with running([os.path.join(FOLDER, "DxvkCaptureTest.exe"), MODULE], cwd=FOLDER, env=environment | slow):
        wait_for_shaders(FOLDER)
        expect("frames with them", "wait_frames", frames=3)
        entries = list_calls()
        names = [entry["name"] for entry in entries if str(entry.get("name", "")).startswith("DrawTest")]
        calls = [entry for entry in entries if entry.get("hash")]
        check("both passes ran before each call", len(names) == 2 * len(calls) and len(calls) >= 3, [(entry.get("name"), entry.get("hash")) for entry in entries])
        wait_for_pipelines()
        calls = [entry for entry in list_calls() if entry.get("hash")]
        if check("the app's calls", len(calls) >= 3, entries):
            fill, scene, final = calls[:3]
            read("the scene draw's left half", [0.5, 0.25, 0.125], hash=scene["hash"], x=0)
            read("the scene draw's right half", [1, 0.5, 0.25], hash=scene["hash"], x=639)
            read("the final draw's left half", [0.25, 0.125, 0.0625], tolerance=0.003, hash=final["hash"], x=0)
            uav = (expect("the compute call", "trace_get", index=fill["index"]).get("uavs") or [{}])[0]
            output = texels("the compute output", hash=fill["hash"], view="uav", slot=uav.get("slot"), space=uav.get("space", 0))
            if output is not None:
                is_texel("the compute output's texel", output[0, 7, 5], [5, 7, 0.5, 1])
            check_dxvk_textures(fill, scene, final, uav)
            check_dxvk_keys(fill, scene, final)
            check_dxvk_recipe(final)
    # Its first frames have pipelines linked from libraries, with more dynamic states than the ones it uses later
    check("no pass was refused", "doesn't run" not in read_log(FOLDER))
    check_dxvk_log(FOLDER)
    if X86 and MODE == "sets" and not SPLITS:
        check_no_provider(environment)


def get_frame_generation(provider):
    """Its settings in the file, `provider` "Off" for the toggle"""
    return "[Luma.FrameGeneration]\nEnabled = false\n" if provider == "Off" else f'[Luma.FrameGeneration]\nEnabled = true\nProvider = "{provider}"\n' + os.environ.get("LUMA_TEST_FG_SETTINGS", "")


def check_no_provider(environment):
    """Frame generation is wanted without the 64 bit helper's files: it must be as without"""
    set_output(FOLDER, "SDR", get_frame_generation("Auto"))
    with running([os.path.join(FOLDER, "DxvkCaptureTest.exe"), MODULE], cwd=FOLDER, env=environment | {"LUMA_TEST_FRAME_GENERATION": "1"}):
        wait_for_shaders(FOLDER)
        expect("frames without a provider", "wait_frames", frames=3)
        info = expect("no provider: the state for MCP", "fg_state").get("frame_generation", {})
        check("no provider: its reason", "its files are missing" in info.get("unavailable_reason", ""), info)
    used = set(re.findall(r"(?m)^info:\s+(VK_\w+)$", check_dxvk_log(FOLDER)))
    if GPU == "nvidia":
        check("no provider: DXVK uses none of what Luma's swapchain can't do", not used & set(REFUSED["FSR FG"]), used)
    check_dxgi_output("no provider", GPU == "nvidia")


def check_d3d9():
    """Dxvk9Test.exe: a 32 bit game, whose shaders the 64 bit helper compiles"""
    set_output(FOLDER, "SDR")
    clear_shader_cache()
    command, environment = [os.path.join(FOLDER, "Dxvk9Test.exe"), MODULE], get_d3d9_environment()
    with running(command, cwd=FOLDER, env=environment):
        wait_for_shaders(FOLDER)
        log = read_log(FOLDER)
        check("the helper compiled Luma's shaders", re.search(r"[1-9][0-9]* compiled, [0-9]+ from the cache, 0 failed for Vulkan", log), [line for line in log.splitlines() if "Shaders" in line])
        wait_for_pipelines()
        calls = [entry for entry in list_calls() if entry.get("hash")]
        if not check("the game's draws", len(calls) >= 2, calls):
            return
        scene, final = calls[:2]
        read("the scene draw's left half", [1, 0.5, 0.25], hash=scene["hash"], x=0)
        read("the scene draw's right half", [2, 1, 0.5], hash=scene["hash"], x=639)
        read("the final draw's left half", [0.5, 0.25, 0.125], tolerance=0.003, hash=final["hash"], x=0)
        keys = []
        for name, entry in (("ScenePS", scene), ("FinalPS", final)):
            key = expect(f"{name}'s state", "shader_state", hash=entry["hash"]).get("dxvk_key") or ""
            keys.append(key)
            if MODE == "d3d9old":
                with open(os.path.join(FOLDER, name + ".dxso"), "rb") as file:
                    wanted = "FS_" + hashlib.sha1(file.read()).hexdigest()
                check(f"{name}'s key is its bytecode's SHA-1", key == wanted, f"{key} instead of {wanted}")
            else:
                check(f"{name} has DXVK's key", re.fullmatch(r"fs\.[0-9a-f]{32}", key), key)
        check("each shader has its own key", keys[0] != keys[1], keys)

        check_key(scene, keys[0])
        # Compiled while the game runs, with D3D9's registers. The scene's file has the key of another GPU's too.
        others = keys[0][:3] + "0" * (len(keys[0]) - 3)
        by_key = {
            (f"{others}_{keys[0]}", "ps"): f"#ifdef _{keys[0].replace('.', '_')}\n#define SCALE 3.0\n#elif defined(_{others.replace('.', '_')})\n#define SCALE 0.0\n#endif\n"
                                           "cbuffer Constants : register(b0) { float4 color : packoffset(c5); }\n"
                                           "float4 main(float2 uv : TEXCOORD0) : SV_Target0 { return color.bgra * (uv.x < 0.5 ? 1.0 : SCALE); }\n",
            # Mirrored, with a cbuffer of Luma's
            (keys[1], "ps"): '#include "Includes/Core/Common.hlsl"\nTexture2D<float4> source : register(t0);\nSamplerState source_sampler : register(s0);\n'
                             "float4 main(float2 uv : TEXCOORD0) : SV_Target0 { return source.Sample(source_sampler, float2(1.0 - uv.x, uv.y)) * 0.25 * (LumaSettings.SwapchainSize.x / 640.0); }\n"}
        reload_shaders(by_key)
        read("the scene draw replaced by its key, left", [0.25, 0.5, 1], hash=scene["hash"], x=0)
        read("the scene draw replaced by its key, right", [0.75, 1.5, 3], hash=scene["hash"], x=639)
        final_left, final_right = [0.1875, 0.375, 0.75], [0.0625, 0.125, 0.25]
        read("the final draw replaced by its key, left", final_left, tolerance=0.003, hash=final["hash"], x=1)  # D3D9's first pixel is at 0, which wraps
        read("the final draw replaced by its key, right", final_right, tolerance=0.003, hash=final["hash"], x=639)
        calls = {entry["hash"]: entry for entry in list_calls() if entry.get("hash")}
        check("the trace has the replacements", all(calls.get(entry["hash"], {}).get("variant") == "file" for entry in (scene, final)), calls)
        expect("the game's shaders again", "reload_shaders", unload=True)
        read("the final draw without the replacements", [0.5, 0.25, 0.125], tolerance=0.003, hash=final["hash"], x=0)
        # One of the SPIR-V's hash is the more exact name. Its constants aren't D3D9's.
        reload_shaders(by_key | {(scene["hash"], "ps"): '#include "Includes/Core/Common.hlsl"\nfloat4 main() : SV_Target0 { return float4(0.75, 0.5, LumaSettings.SwapchainSize.x / 640.0, 1.0); }\n'})
        read("the scene draw replaced by its hash", [0.75, 0.5, 1], hash=scene["hash"])
        read("the final draw after it", [0.1875, 0.125, 0.25], tolerance=0.003, hash=final["hash"])
        with open(get_file(scene["hash"], "ps"), "w") as file:
            file.write("float4 main() : SV_Target0 { return nothing; }\n")
        errors = expect("a reload with an error", "reload_shaders").get("compilation_errors") or ""
        check("the error names the file's line", re.search(r"hlsl:1:\d+: error: use of undeclared identifier 'nothing'", errors), errors)
        check_refused(final, keys[1], "Texture2D<float4> source : register(t3);\nfloat4 main() : SV_Target0 { return source.Load(int3(0, 0, 0)); }\n", "t3")
        check_refused(final, keys[1], "float4 main(float2 uv : TEXCOORD1) : SV_Target0 { return uv.xyxy; }\n", "TEXCOORD1")
        if MODE != "d3d9old":  # All the constants are there up to 2.x
            check_refused(scene, keys[0], "cbuffer Constants : register(b0) { float4 color : packoffset(c5); float4 other : packoffset(c7); }\nfloat4 main() : SV_Target0 { return color + other; }\n", "the game's shader")
        read("the scene draw with the game's shader", [1, 0.5, 0.25], hash=scene["hash"], x=0)
        reload_shaders({})
    check_dxvk_log(FOLDER)
    check_indexed()
    check_callback(command, keys[0], environment, "c5 true 1 0.5 0.25, t0 1x1")
    # Whose shader doesn't read c5: all the constants are there up to 2.x
    check_callback(command, keys[1], environment, ("c5 true 1 0.5 0.25" if MODE == "d3d9old" else "c5 false 0 0 0") + ", t0 640x360")
    check_dxvk_choice(command, environment)
    check_constants()
    if MODE == "d3d9amd":  # What the rest checks has no constants
        return
    check_d3d9_live(keys[1])
    check_splits()
    if has_hdr():
        check_splits()
        # AMD's driver offers no HDR to a window on another GPU's display, the layer does on both
        for layer in (False, True) if GPU == "nvidia" else (True,):
            check_d3d9_hdr(layer)


def check_d3d9_publishing():
    """A replacement named by the key in a released mod, whose pipelines are only followed for the shaders that have a file. Without the dev MCP: the app tells its texel"""
    def is_near(texel, wanted):
        return texel and len(texel) == 6 and all(abs(a - b) <= 1 for a, b in zip(bytes.fromhex(texel), bytes.fromhex(wanted)))

    def run(name, wanted):
        with subprocess.Popen([os.path.join(FOLDER, "Dxvk9Test.exe"), MODULE], cwd=FOLDER, env=get_dxvk_environment(GPU, FOLDER, LUMA_TEST_UNPATCHED="1"), stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0) as app:
            timer = threading.Timer(60, app.kill)
            timer.start()
            texel = None
            with contextlib.suppress(OSError):  # It ended
                while not is_near(texel, wanted):  # Until the shaders are compiled
                    app.stdin.write(b"t")
                    line = next((line for line in app.stdout if line.startswith((b"texel", b"FAILED"))), b"")
                    texel = line.decode().strip().removeprefix("texel ") or texel
            app.stdin.close()
            app.stdout.read()
            timer.cancel()
        check(name, is_near(texel, wanted), f"{texel} instead of {wanted}")

    set_output(FOLDER, "SDR")
    remove_files()
    clear_shader_cache()
    run("the game's texel", "804020")
    with open(os.path.join(FOLDER, "FinalPS.dxso"), "rb") as file:
        key = "FS_" + hashlib.sha1(file.read()).hexdigest()
    with open(get_file(key, "ps"), "w") as file:
        file.write("Texture2D<float4> source : register(t0);\nSamplerState source_sampler : register(s0);\nfloat4 main(float2 uv : TEXCOORD0) : SV_Target0 { return source.Sample(source_sampler, uv).bgra * 0.5; }\n")
    run("the texel of the shader replaced by its key", "204080")
    os.remove(get_file(key, "ps"))
    check_constants()
    check_dxvk_log(FOLDER)


DISPLAY_MAP = """#include "Includes/Core/Common.hlsl"
#include "Includes/Tonemap/GammaCanvasDisplayMap.hlsl"
float4 main(float4 position : SV_Position) : SV_Target0
{
   const float3 scene = position.x * 2.0 < LumaSettings.SwapchainSize.x ? 0.5 : 8.0;
   return float4(linear_to_gamma(GammaCanvasDisplayMap(scene, 1.0, 1.0, 0.0)), 1.0);
}
"""


def check_d3d9_live(key):
    """The upgrades of the game's 8 bit targets off and on again while it runs, with the descriptor sets DXVK has without the newer extensions. Then with
    the shader that reads and draws to them, FinalPS, replaced by its key."""
    print("  the upgrades while it runs:")
    set_output(FOLDER, "SDR")
    environment = get_dxvk_environment(GPU, FOLDER, LUMA_TEST_D3D9_HDR="1", DXVK_CONFIG="dxvk.enableDescriptorHeap=False;dxvk.enableDescriptorBuffer=False")
    with running([os.path.join(FOLDER, "Dxvk9Test.exe"), MODULE, "hdr"], cwd=FOLDER, env=environment):
        wait_for_shaders(FOLDER)
        wait_for_pipelines()
        for on, mirrored in ((True, False), (False, False), (True, False), (False, True), (True, True)):
            if mirrored and not on:
                reload_shaders({(key, "ps"): "Texture2D<float4> source : register(t0);\nSamplerState source_sampler : register(s0);\n"
                                             "float4 main(float2 uv : TEXCOORD0) : SV_Target0 { return source.Sample(source_sampler, float2(1.0 - uv.x, uv.y)) * 0.5; }\n"})
            expect(f"the upgrades {on}", "set_setting", name="Luma.Resources.Upgrades", value=on)
            call("wait_frames", frames=30)
            # Those from before the switch stay as long as one of DXVK's sets names them, until it writes the set again
            deadline = time.time() + 10
            while True:
                live = ((expect("status", "status").get("resources") or {}).get("vulkan") or {}).get("live") or {}
                if live.get("switched") == (0 if on else 3) or time.time() > deadline:
                    break
                call("wait_frames", frames=10)
            print(f"       {10 - (deadline - time.time()):.1f} s until the old ones are gone")
            images = [{key: image.get(key) for key in ("game_format", "format", "size", "reason")} for image in live.get("images", [])]
            print(f"       {live.get('switched')} made again, {live.get('behind')} behind: {images}")
            # The game's two targets and its back buffer. StretchRect writes to the second target with a dispatch or a copy, as the device likes.
            check(f"all three images follow, upgrades {on}", live.get("behind") == 0 and live.get("switched") == len(images) == (0 if on else 3), images)
            wanted = "R16G16B16A16_FLOAT" if on else "B8G8R8A8_UNORM"
            check(f"none has another format, upgrades {on}", all(image["format"] == wanted for image in images), images)
            # By what the draws are: the scene's, then FinalPS to the first target and to the back buffer, which reads the second target. A StretchRect is between them,
            # which may have a shader too.
            entries = list_calls()
            hashes = [entry.get("hash") for entry in entries]
            final = [entry for entry in entries if entry.get("hash") and hashes.count(entry["hash"]) == 2]
            if not check(f"the two draws of FinalPS, upgrades {on}", len(final) == 2 and final[0]["hash"] == final[1]["hash"], entries):
                continue
            print(f"       {[(entry['type'], entry.get('hash'), entry.get('rt0')) for entry in entries]}")
            source = details_of(f"the back buffer's draw, upgrades {on}", final[1]["index"], srvs={"format": wanted}).get("srvs", [{}])[0]
            place = {"slot": source.get("slot", 0), "space": source.get("space", 0)}
            check(f"both of its targets have the format, upgrades {on}", all(entry.get("rt0", "").startswith(wanted) for entry in final), final)
            replaced = ", the shader replaced by its key" if mirrored else ""
            for name, index, view, scale, swapped in (("the first target", final[0]["index"], {"view": "rtv"}, 1, mirrored), ("the second target", final[1]["index"], {"view": "srv", **place}, 1, mirrored),
                                                      ("the back buffer", final[1]["index"], {"view": "rtv"}, 0.5, False)):
                for side, x, texel in (("dark", 1, [2, 1, 0.5]), ("bright", 478, [4, 2, 1])):
                    values = [value * scale if on else min(value, 1) * scale for value in texel]
                    read(f"{name}'s {side} half, upgrades {on}{replaced}", values, tolerance=0.003, index=index, **view, x=479 - x if swapped else x)
        reload_shaders({})
    check_dxvk_log(FOLDER)


def check_d3d9_hdr(layer):
    """The game's values above 1 through its 8 bit targets and back buffer to the display, or to the HDR surface of PresentLayer.cpp"""
    print("  the test's own HDR surface:" if layer else "  the display's surface:")
    environment = get_dxvk_environment(GPU, FOLDER, LUMA_TEST_D3D9_HDR="1", DXVK_HDR="1", DXVK_CONFIG="dxgi.enableHDR=True")  # D3D9 has none of these: nothing may change
    if layer:
        environment["VK_INSTANCE_LAYERS"] = "VK_LAYER_LUMA_present"

    def check_image(name, output):
        call("wait_frames", frames=30)
        image = texels(name, view="swapchain")
        if image is None:
            return
        for side, x, wanted in (("left", 8, [1, 0.5, 0.25]), ("right", -8, [2, 1, 0.5])):
            found, wanted = image[0, image.shape[1] // 2, x, :3].astype(np.float64), np.array(wanted)
            if output == "SDR":
                check(f"{name}: the {side} half, clipped", np.abs(found - np.minimum(wanted, 1)).max() < 0.005, (found, wanted))
                continue
            nits = wanted**2.2 * 203
            shown = displayed(output, found) * 80
            check(f"{name}: the {side} half in nits", np.abs(shown / nits - 1).max() < 0.02, (found, shown, nits))
        return image

    def set_window(name, mode):
        """The size of the client area after it, and the game's"""
        before = app_log.count(f"window {mode}\n")
        tell(mode)
        deadline = time.time() + 20
        while app_log.count(f"window {mode}\n") == before and time.time() < deadline:
            time.sleep(0.02)
        if check(f"{name} is set", app_log.count(f"window {mode}\n") > before, app_log[-5:]):
            return re.match(r"client (\d+)x(\d+) of (\d+)x(\d+)", [line for line in app_log if line.startswith("client")][-1]).groups()

    set_output(FOLDER, "HDR10")
    with running([os.path.join(FOLDER, "Dxvk9Test.exe"), MODULE, "hdr"], cwd=FOLDER, env=environment):
        check_image("the window in HDR10", "HDR10")
        for output in ("scRGB", "SDR", "HDR10"):
            expect(f"{output} while it runs", "set_setting", name="Luma.Display.OutputMode", value=output)
            # AMD's surface has no float format for the layer to offer with it
            stays = GPU == "amd" and output == "scRGB" and "the surface can't present scRGB" in read_log(FOLDER)
            check_image(f"the window switched to {output}{', which stays HDR10' if stays else ''}", "HDR10" if stays else output)
        for mode, name in (("b", "borderless"), ("f", "exclusive fullscreen"), ("w", "the window again")):
            size = set_window(name, mode)
            if mode == "w" and size and size[:2] != size[2:]:
                # A window that isn't the game's size, by DXVK 1.x: its log and Luma's have to say so. The next reset is right again.
                with open(os.path.join(FOLDER, "Dxvk9Test_d3d9.log"), encoding="utf-8", errors="replace") as file:
                    version = re.search(r"DXVK: v?(\d+)\.(\S+)", file.read())
                check(f"only DXVK before 2.0 changes the window's size: {'x'.join(size[:2])}", version and int(version[1]) < 2, version and version[0])
                check("Luma's log tells it", f"DXVK {version[1]}.{version[2]} gives a D3D9 game's window its old size back" in read_log(FOLDER))
                size = set_window("the window with its size", mode)
                check("it has the game's size", size and size[:2] == size[2:], size)
            image = check_image(name, "HDR10")
            if image is not None and mode != "w":
                check(f"{name} has the display's size", image.shape[2] > 640, image.shape)
        log = read_log(FOLDER)
        check("the surface has HDR10", "the surface can't present HDR10" not in log)
        check("no upgrade was refused", "keeps VkFormat" not in log, [line for line in log.splitlines() if "keeps VkFormat" in line])
        # What a game's mod does last: the scene, which goes far above the paper white, mapped to the display's peak and encoded as the game's
        final = [entry for entry in list_calls() if entry.get("hash")][-1]
        with open(os.path.join(FOLDER, "Luma", "Shaders", f"Test_{final['hash']}.ps_5_0.hlsl"), "w") as file:
            file.write(DISPLAY_MAP)
        errors = expect("a reload", "reload_shaders").get("compilation_errors")
        check("the display map compiles", not errors, errors)
        call("wait_frames", frames=30)
        expect("a peak of 600 nits", "set_setting", name="Luma.Display.PeakWhite", value=600)
        call("wait_frames", frames=3)
        image = texels("the mapped image", view="swapchain")
        if image is not None:
            dark, bright = (displayed("HDR10", image[0, 100, x, :3].astype(np.float64)) * 80 for x in (8, -8))
            check("half the paper white stays", np.abs(dark / 101.5 - 1).max() < 0.02, dark)
            shoulder = 600 / 203 - 0.18
            position = shoulder / (8 - 0.18)  # CInfinityRolloff.hlsl
            wanted = (0.18 + shoulder / (position + 2**-position)) * 203
            check("8 times the paper white comes below the peak as the display map calculates it", np.abs(bright / wanted - 1).max() < 0.02, (bright, wanted))
    check_dxvk_log(FOLDER)
    os.remove(os.path.join(FOLDER, "Luma", "Shaders", f"Test_{final['hash']}.ps_5_0.hlsl"))


def check_effects():
    """EffectsTest.exe compares Core's image effects with D3D11's by itself. All of them run in its last frames."""
    passes = ["RCAS_PS", "Bloom_Downsample_PS", "Bloom_Prefilter_PS", "Bloom_Upsample_PS", "Bloom_Combine_PS", "SMAA_Edge_PS", "SMAA_Weights_PS", "SMAA_Blend_PS",
              "XeGTAO_Prefilter", "XeGTAO_Main", "XeGTAO_Denoise", "XeGTAO_Final"]
    set_output(FOLDER, "SDR")
    with running([os.path.join(FOLDER, "EffectsTest.exe"), GPU, MODULE], cwd=FOLDER, env=VALIDATED):
        wait_ready("the app did all its cases")
        names = {entry.get("name") for entry in list_calls()}
        check("the effects' passes are in the capture by name", names.issuperset(passes), set(passes) - names)
        textures = {texture["name"]: texture for texture in (expect("status", "status").get("vulkan") or {}).get("luma_textures", [])}
        wanted = {"smaa_edges": [333, 187, 1], "smaa_t2x_a": [333, 187, 1], "bloom_level_0": [166, 187, 1], "xegtao_depth": [333, 187, 1], "xegtao_lut": [64, 64, 1]}
        check("their textures are listed", all(name in textures and textures[name]["size"] == size for name, size in wanted.items()), textures)
    check_app()


def check_publishing():
    """Without the trace and the dev MCP: the app's own checks, in the mode with the most of Luma in its way"""
    set_output(FOLDER, "SDR")
    run_app([os.path.join(FOLDER, "VulkanDrawTest.exe"), GPU, "upgraded", MODULE, "validate"], cwd=FOLDER, env=VALIDATED)


def check_splits():
    """Of the app's last start, whose log it is"""
    if not SPLITS:
        return
    log = read_log(FOLDER)
    check("the module split the app's command buffers", "DrawTest: 10 splits" in log)
    refused = {line.split("DrawTest: no split, ")[1] for line in log.splitlines() if "DrawTest: no split, " in line}
    # VariantsTest.cpp binds a ray tracing pipeline
    check("no other split was refused", refused <= ({"the game called a command for a ray tracing pipeline, which can't be done again"} if MODE == "variants" else set()), refused)


def check_split():
    """SplitTest.exe splits its command buffers itself, and checks their parts"""
    set_output(FOLDER, "SDR")
    run_app([os.path.join(FOLDER, "SplitTest.exe"), GPU, MODULE], cwd=FOLDER, env=VALIDATED)


def check_latency():
    """LatencyTest.exe checks who lowers its latency by itself"""
    set_output(FOLDER, "SDR")
    run_app([os.path.join(FOLDER, "LatencyTest.exe"), GPU, MODE, MODULE], cwd=FOLDER, env=VALIDATED)


def check_uploads():
    """UploadTest.exe checks the contents of Luma's textures by itself"""
    set_output(FOLDER, "SDR")
    run_app([os.path.join(FOLDER, "UploadTest.exe"), GPU, MODULE], cwd=FOLDER, env=VALIDATED)
    log = read_log(FOLDER)
    for name, text in (("Luma's cbuffers", "Luma's cbuffers can't be bound"), ("its composition", "display composition couldn't be created")):
        check(f"{name} without video memory the CPU writes", text not in log)
    large = "bytes of Luma's texture \"test_upload_large\": it's zero until there is"
    for name, text in (("the texture without memory for its upload", large), ("its upload", 'the contents of Luma\'s texture "test_upload_large" are uploaded now'),
                       ("the temporary the device can't have", 'the device can\'t have Luma\'s texture "transient"'),
                       ("the failed submission", "the contents of 1 textures of Luma's couldn't be uploaded")):
        check(f"{name} is logged once", log.count(text) == 1, log.count(text))
    check("a device lost at a submit is reported once", log.count("was lost (vkQueueSubmit)") == 1, log[-600:])


def check_display():
    """DisplayTest.exe checks what its swapchains present by itself"""
    hdr = has_hdr()
    set_output(FOLDER, "HDR10" if hdr else "SDR")
    clear_shader_cache()
    output = run_app([os.path.join(FOLDER, "DisplayTest.exe"), GPU, MODULE], cwd=FOLDER, env=VALIDATED)
    # AMD's driver offers no HDR to a window on another GPU's display
    if hdr and not (GPU == "amd" and "the surface can't present HDR10" in read_log(FOLDER)):
        check("the output is HDR10", "  presents HDR10\n" in output)
    log = read_log(FOLDER)
    back = [line.split("window, ")[-1].strip() for line in log.splitlines() if "UI: the overlay goes back to the game's window" in line]
    check("a lost device is reported once, without the driver's report", [log.count(text) for text in ("was lost (vkQueuePresentKHR)", "no fault report for it", "Vulkan fault:")] == [1, 1, 0], log[-600:])
    check("the overlay's own window is given up once for each of the two errors, with the reason",
          len(back) == 2 and "vkQueueSubmit failed" in back[0] and "can't present to its window" in back[1], back)


def check_display_publishing():
    """DisplayTest.exe publishing: composition's shader of a mod, in a released one"""
    set_output(FOLDER, "SDR")
    run_app([os.path.join(FOLDER, "DisplayTest.exe"), GPU, MODULE, "publishing"], cwd=FOLDER, env=VALIDATED)


def check_surface():
    """DisplayTest.exe surface: a display, a surface and a lost device of the test's own"""
    set_output(FOLDER, "SDR", '[Development.Swapchain]\nScale = 1.5\n[Development.Validation]\nDred = true\n')
    clear_shader_cache()
    run_app([os.path.join(FOLDER, "DisplayTest.exe"), GPU, MODULE, "surface"], cwd=FOLDER, env=VALIDATED)
    log = read_log(FOLDER)
    for text in ("turning Windows HDR on for the HDR output picked: done", "can't change the format on Vulkan", "can only change the tearing flag", "have no meaning on Vulkan",
                 "can't give a game exclusive fullscreen", "asks for the display mode 1234x777"):
        check(f"the log has \"{text}\"", log.count(text) == 1, log.count(text))
    check_report(log, has_validation=os.environ.get("LUMA_TEST_ARCH") != "x86")
    # In a folder of its own: a driver must not see an exe path with another device
    folder = os.path.join(FOLDER, "handles")
    shutil.copytree(FOLDER, folder, ignore=shutil.ignore_patterns("handles"), dirs_exist_ok=True)
    set_output(folder, "SDR", DRED)
    run_app([os.path.join(folder, "DisplayTest.exe"), GPU, os.path.join(folder, "vulkan-1.dll"), "handles"], cwd=folder, env=dict(os.environ, LUMA_TEST_SEEDS="1"))
    check_report(read_log(folder), has_validation=False)


def check_report(log, has_validation):
    """Of the lost device that DisplayTest.cpp's CheckLostDevice invents"""
    faults = get_faults(log)
    knows_addresses = "the objects at its address," in log  # VK_EXT_device_address_binding_report
    objects = [line for line in faults if line.startswith(("  existing ", "  recently freed ", "  no object is there")) or "what is at an address isn't known" in line]
    queues = [line for line in faults if line.startswith("queue ")]
    rest = [line for line in faults if line not in objects and line not in queues]
    check("a lost device is reported once, with the driver's report and Luma's last 16 passes", log.count("was lost (vkWaitForFences)") == 1 and len(rest) == 4 and rest[0] == "the layer's fault" and
          re.fullmatch(r"invalid write at 0x[0-9A-F]+ \(within 0x1000\)", rest[1]) and rest[2:] ==
          ["the layer's code (code 0x7, data 0x9)", "Luma's passes recorded last, the newest at the end: " + ", ".join([*(f"pass {i}" for i in range(5, 20)), "DisplayComposition"])], faults)
    check("the report has the buffer that was at the address", any(re.match(r'  recently freed (buffer|memory) 0x[0-9A-F]+ "Gone \1", 0x[0-9A-F]+ bytes at 0x', line) for line in objects) if knows_addresses
          else len(objects) == 1 and ("not with the validation layer" if has_validation else "not on this device") in objects[0], objects)
    check("validation has handles of its own", not (has_validation and knows_addresses), knows_addresses)
    freed = [line.split(' "')[0].split(",")[0] for line in objects if line.startswith("  recently freed ")]
    check("each object once", len(set(freed)) == len(freed), objects)
    # The GPU is ahead of it: it waits for the CPU
    gated = [line for line in queues if '"Gated"' in line]
    check("and the command buffer that waits, with the game's shader", len(gated) == 1 and re.fullmatch(
        r"queue 0x[0-9A-F]+ \(graphics\), command buffer 0x[0-9A-F]+ \"Gated\" \(the game's\): 0 of 3 operations done; around the first not done \(>\): >FillBuffer, Dispatch cs "
        + get_hash("EmptyCS") + ", FillBuffer", gated[0]), queues)
    check("and the last operation before it", sum(bool(re.fullmatch(r"queue 0x[0-9A-F]+ \(graphics\): the last done before that: \w+.* in command buffer 0x[0-9A-F]+ \((Luma's|the game's)\)", line)) for line in queues) == 1, queues)


def get_faults(log):
    return [line.split("Vulkan fault: ")[-1] for line in log.splitlines() if "Vulkan fault: " in line]


def check_reshade():
    """DisplayTest.exe checks what its images have by itself, then the trace and the status are read"""
    set_output(FOLDER, "HDR10")
    environment = dict(VALIDATED)
    if MODE == "reshadelayer":
        environment["VK_LAYER_PATH"] += ";" + os.path.join(FOLDER, "ReShade")
    with running([os.path.join(FOLDER, "DisplayTest.exe"), GPU, MODULE, MODE], cwd=FOLDER, env=environment):
        if wait_ready("the app's checks end"):
            reshade = str(expect("luma_status", "status").get("reshade"))
            for _ in range(50):  # It can be read between ReShade's present event and its effects
                if "effects ran in the last frame" in reshade:
                    break
                reshade = str(call("status").get("reshade"))
            for text in ("its Vulkan layer below Luma", "added by Luma" if MODE != "reshadelayer" else "not loaded by Luma", "on (API 20)", "Luma's overlay draws after ReShade's effects",
                         "effects ran in the last frame", "effects draw on the composed image", "1 add-on handlers kept out" if MODE != "reshadereal" else "add-on handlers kept out"):
                check(f"luma_status has \"{text}\"", text in reshade, reshade)
            calls = Harness.list_calls(include_third_party=True)
            names = [(entry["type"], entry.get("name")) for entry in calls]
            dispatches = [entry for entry in calls if entry["type"] == "shader"]
            work = [entry for entry in calls if entry["type"] == "third_party"]
            check("the trace has the app's own dispatch", len(dispatches) == 1, names)
            check("the trace has the add-on's in place of the other, with its shader", len(work) == 2 and work[0].get("name") == "DisplayTest.exe (Dispatch intercepted)" and
                  dispatches and work[0].get("hash") == dispatches[0].get("hash"), work)
            check("the trace has ReShade's work of the present", work and work[-1].get("name", "").startswith("ReShade and add-on work at the last present"), work)
    check_app()
    log = read_log(FOLDER)
    for text in ("ReShade bridge: on", "at the first present, its Vulkan layer is below Luma", "Luma's overlay draws below ReShade's Vulkan layer", "the queue has no graphics, or frame generation has the swapchain"):
        check(f"the log has \"{text}\" once", log.count(text) == 1, log.count(text))


def check_variants():
    """VariantsTest.exe checks what its replaced shaders wrote by itself"""
    set_output(FOLDER, "SDR")
    output = run_app([os.path.join(FOLDER, "VariantsTest.exe"), GPU, MODULE], timeout=120, cwd=FOLDER, env=VALIDATED)
    log = read_log(FOLDER)
    refused = '"nothing_of_lumas", which it reads in Luma\'s descriptor set, isn\'t a resource of Luma\'s'
    check("the patch that reads what isn't Luma's is refused once in each of the app's 8 rounds, with the reason", log.count(refused) == 8, log.count(refused))
    if "skipped: descriptor heaps" in output:
        return
    for reason in ("none is bound", "the CPU doesn't have its memory mapped", "it isn't at the end of its buffer", "it would be larger than the device's", "blocks of textures in the game's resource heap are all in use"):
        lines = [line for line in log.splitlines() if "a replaced shader's draws run the game's" in line and reason in line]
        check(f"the refusal is logged once: {reason}", len(lines) == 1, lines)


def check_replaced():
    """ReplacedTest.exe checks how the sets of its replaced shaders are bound by itself: for the card's own driver, and on NVIDIA's again as if it was AMD's (PresentLayer.cpp)"""
    set_output(FOLDER, "SDR")
    command = [os.path.join(FOLDER, "ReplacedTest.exe"), GPU, MODULE, *(["passes"] if MODE == "replaced" else [])]
    for more in ({}, {"LUMA_LAYER_AMD_DRIVER": "1"}) if GPU == "nvidia" else ({},):
        run_app(command, cwd=FOLDER, env=dict(VALIDATED, **more))


def check_readback():
    """ReadbackTest.exe checks what the module reads by itself, then the dev MCP reads its dispatch"""
    set_output(FOLDER, "SDR")
    command = [os.path.join(FOLDER, "ReadbackTest.exe"), GPU, MODULE]
    # The validation layer gives every object a handle of its own otherwise, unlike a driver
    environment = dict(VALIDATED, VK_KHRONOS_VALIDATION_UNIQUE_HANDLES="0")
    unasked = "doesn't set Resources::Bindings::Options::read_buffers"
    # The trace copies them in Development
    created = re.search(r"made with 0x20: (\w+)", run_app([*command, "off"], cwd=FOLDER, env=environment))
    check("only a buffer something may read gets the usage for it", created and created[1] == ("0x20" if MODE == "readbackpublishing" else "0x21"), created)
    check("the module's missing option is logged once", read_log(FOLDER).count(unasked) == 1)
    run_app([*command, "now"], cwd=FOLDER, env=environment)
    log = read_log(FOLDER)
    for way in ("are read from the source of the copies that upload them", "are read from their own buffers, which the CPU has mapped"):
        check(f"the log says once that constants {way}", log.count(way) == 1, log.count(way))
    if MODE == "readbackpublishing":
        created = re.search(r"made with 0x20: (\w+)", run_app([*command, "off"], cwd=FOLDER, env=dict(environment, LUMA_TEST_MOTION="1")))
        check("motion vectors get it too, for last frame's buffers", created and created[1] == "0x21", created)
        run_app([*command, "all"], cwd=FOLDER, env=environment)
    else:
        with running([*command, "hold"], cwd=FOLDER, env=environment):
            if wait_ready("the app did all its steps"):
                check_readback_tools()
        check_app()
    log = read_log(FOLDER)
    for reason, count in {"it's sparse": 1, "it has no memory yet": 1, "it was created without the transfer source usage": 1, "it was destroyed": 1, "aren't in its 260": 1,
                          "goes on in another command buffer": 1, unasked: 0}.items():
        if reason == "it's sparse" and "a sparse buffer" not in "".join(app_log) and MODE != "readbackpublishing":
            continue
        check(f'the refusal "{reason}" is logged {count} times', log.count(reason) == count, log.count(reason))


def check_readback_tools():
    with open(os.path.join(FOLDER, "ReadbackCS.spv"), "rb") as file:
        value = f"0x{zlib.crc32(file.read()):08X}"

    def words(result):
        return [int(word, 16) for word in re.findall(r"0x([0-9A-Fa-f]{8})", " ".join(result.get("rows", [""])[:1]))]

    # In video memory, at a dynamic offset: the frame, its slice, the mark with the frame and its complement
    for index in range(3):
        found = words(expect(f"constants in video memory, read {index + 1}", "read_cbuffer", hash=value, slot=0, space=0))
        check("their values", len(found) == 4 and found[1] == found[0] % 3 and found[2] == 0xA5A50000 + found[0] and found[3] == found[0] ^ 0xFFFFFFFF, found)
    found = words(expect("mapped constants", "read_cbuffer", hash=value, slot=2, space=0))
    check("their values too", len(found) == 4 and found[0] == 0xA5A50000 and found[1] == found[2] * 7 % 256, found)
    output = texels("the output", hash=value, view="uav", slot=1)
    if output is not None:
        bits = output[0, 0, :, 0].astype(np.int64)
        check("the output's values", len(bits) == 65 and (bits[:64] - bits[0] == np.arange(64)).all(), bits[:8])
    reads = expect("a pass", "read_pass", hash=value, reads=["cb:0", "cb:2", "uav:1"]).get("reads", [])
    check("its reads", len(reads) == 3 and "error" not in str(reads), reads)
    rows = [row for entry in reads if isinstance(entry.get("rows"), list) for row in entry["rows"]]
    check("the rows at a dynamic offset are in the bound range", rows and "outside bound range" not in str(rows), rows)
    expect("a watch of constants in video memory", "watch", action="set", name="local", source="cbuffer", hash=value, slot=0, offset=2, count=1)
    expect("some frames", "wait_frames", frames=12)
    watch = (expect("the watch", "watch", action="read").get("watches") or [{}])[0]
    check("its samples", watch.get("frames_sampled", 0) >= 4 and not watch.get("frames_missed"), watch)
    expect("the watch's end", "watch", action="clear")


def check_tracking():
    """TrackingTest.exe checks by itself how Luma's passes fit between the game's commands"""
    set_output(FOLDER, "SDR")
    run_app([os.path.join(FOLDER, "TrackingTest.exe"), GPU, MODULE], timeout=120, cwd=FOLDER, env=VALIDATED)
    run_app(get_alone(), timeout=60, cwd=os.path.join(FOLDER, "alone"), env=VALIDATED)


def check_tracking_dred():
    """The same with the progress markers of a lost device's report between all commands: the validation layer knows where they aren't allowed"""
    set_output(FOLDER, "SDR", DRED)
    run_app([os.path.join(FOLDER, "TrackingTest.exe"), GPU, MODULE, "dred"], timeout=120, cwd=FOLDER, env=VALIDATED)
    faults = get_faults(read_log(FOLDER))
    queues = [line for line in faults if line.startswith("queue ")]
    check("the report of a device that did everything", queues and all("every command buffer finished" in line for line in queues), faults)
    check("its last operation is Luma's pass", any(re.search(r"finished, the last with Dispatch \(Luma's \"TrackingTest compute\"\) in command buffer 0x[0-9A-F]+ \(the game's\)", line) for line in queues), queues)


DRED = "[Development.Validation]\nDred = true\n"


def check_draw_cost():
    """What the option costs the CPU at a draw. A folder each: a driver must not see an exe path with another device"""
    for name, more in (("off", ""), ("on", DRED)):
        folder = os.path.join(FOLDER, name)
        shutil.copytree(FOLDER, folder, ignore=shutil.ignore_patterns("on", "off"), dirs_exist_ok=True)
        set_output(folder, "SDR", more)
        output = run_app([os.path.join(folder, "TrackingTest.exe"), GPU, os.path.join(folder, "vulkan-1.dll"), "cost"], timeout=120, cwd=folder)
        found = re.search(r"a draw takes ([0-9.]+) ns", output)
        check(f"a draw with the option {name}", found, output[-300:])
        print(f"  with the option {name}: {found[1] if found else '?'} ns")


def get_load():
    """The part of the CPU's time that the PC uses, for a second"""
    def read_times():
        times = [ctypes.c_uint64() for _ in range(3)]
        ctypes.windll.kernel32.GetSystemTimes(*map(ctypes.byref, times))
        return [value.value for value in times]
    before = read_times()
    time.sleep(1)
    idle, kernel, user = (end - start for start, end in zip(before, read_times()))
    return 1 - idle / (kernel + user)  # The kernel's has the idle one


def read_cost(output):
    """{(motion vectors, threads, phase): [ns, allocations, bytes, locks, waits, ns waited]}, and the other values by name"""
    results, values = {}, {}
    for line in output.splitlines():
        kind, *words = line.split() or [""]
        if kind == "result":
            results[words[0], words[1], words[2]] = [float(word) for word in words[3:]]
        elif kind == "value":
            values[words[0]] = float(words[1])
    return results, values


def print_cost(build, runs, plain):
    """Medians of the rounds. A difference counts when it's in every round outside of what two runs of the same build differ by."""
    has_base = "current" in runs
    other = runs["current" if has_base else "again"]
    print(f"  {build}, per operation" + (", before -> after" if has_base else ""))
    print(f"  {'mv':>2} {'thr':>3} {'phase':<11}{'driver ns':>10}{'ns':>10}" + (f"{'after':>10}{'change':>9}" if has_base else "") + f"{'noise':>17}{'allocs':>9}{'bytes':>9}{'locks':>8}{'waits':>8}{'ns waited':>10}")
    for key in runs["base"][0][0]:
        base, again = ([results[key][0] for results, _ in runs[name]] for name in ("base", "again"))
        noise = [second / first - 1 for first, second in zip(base, again)]
        driver = [results["0", *key[1:]][0] for results, _ in plain]
        line = f"  {key[0]:>2} {key[1]:>3} {key[2]:<11}{statistics.median(driver):10.1f}{statistics.median(base):10.1f}"
        if has_base:
            changes = [results[key][0] / first - 1 for (results, _), first in zip(other, base)]
            is_clear = min(changes) > max(noise) or max(changes) < min(noise)
            line += f"{statistics.median(results[key][0] for results, _ in other):10.1f}{statistics.median(changes):+8.1%}{'*' if is_clear else ' '}"
        line += f"{min(noise):+8.1%}..{max(noise):+7.1%}"
        counts = [statistics.median(results[key][i] for results, _ in other) for i in range(1, 6)]
        print(line + "{:9.2f}{:9.0f}{:8.2f}{:8.3f}{:10.1f}".format(*counts))
    for name in runs["base"][0][1]:
        before, after = (statistics.median(values[name] for _, values in runs[which]) for which in ("base", "current" if has_base else "again"))
        driver = [values[name] for _, values in plain if name in values]
        print(f"  {name}: {before:.1f}" + (f" -> {after:.1f}" if has_base else "") + (f", without Luma {statistics.median(driver):.1f}" if driver else ""))


def check_cost():
    """CostTest.exe in each build, in turns of a random order and each time in a new process: what changes with the time, or with where a process has its memory, is in all of them"""
    folders = {"development": FOLDER} | dict(argument.split("=", 1) for argument in sys.argv[5:])
    alone = os.path.join(FOLDER, "alone")
    os.makedirs(alone, exist_ok=True)
    for file in ("CostTest.exe", "MotionUniformVS.spv", "MotionPS.spv"):
        shutil.copy2(os.path.join(FOLDER, file), alone)
    for folder in folders.values():
        set_output(folder, "SDR")
    # The overlays' layers would be measured too
    environment = {name: value for name, value in os.environ.items() if name != "VK_INSTANCE_LAYERS"} | {"VK_LOADER_LAYERS_DISABLE": "~implicit~"}

    def run(folder, *options, env=environment):
        report = io.StringIO()  # Of dozens of starts: only a failed one's is of use
        with contextlib.redirect_stdout(report):
            output = run_app([os.path.join(folder, "CostTest.exe"), GPU, "none" if folder == alone else os.path.join(folder, "vulkan-1.dll"), *options], timeout=180, cwd=folder, env=env)
        if Harness.failures:
            print(report.getvalue())
            finish()
        return read_cost(output)

    for folder in (alone, FOLDER):  # The app's calls, then with Luma's
        run(folder, "validate", env=VALIDATED | {"VK_LOADER_LAYERS_DISABLE": "~implicit~"})
    # A build's first start compiles its shaders, and "again" is the base's second one in each round
    builds = os.environ.get("LUMA_COST_BUILDS", "publishing development").split()
    turns = [("none", "none", alone)]
    for build in builds:
        base = folders.get("base" + build, folders[build])
        turns += [(build, "base", base), (build, "again", base)]
        if base != folders[build]:
            turns.append((build, "current", folders[build]))
    for folder in dict.fromkeys(folder for *_, folder in turns):
        run(folder)
    load = get_load()
    is_quiet = load < 0.1
    print(f"  the PC uses {load:.0%} of its CPU" + ("" if is_quiet else ": THE TIMES AREN'T RELIABLE, only the allocations, bytes and locks are"))
    done = {}
    for turn in range(int(os.environ.get("LUMA_COST_ROUNDS", 5))):
        for build, name, folder in random.sample(turns, len(turns)):
            done.setdefault(build, {}).setdefault(name, []).append(run(folder))
    for build in builds:
        print_cost(build, done[build], done["none"]["none"])
    path = os.path.join(os.path.dirname(FOLDER), f"{GPU}-cost.json")
    with open(path, "w") as file:
        json.dump({"load": load, "runs": {build: {name: [{"results": {" ".join(key): value for key, value in results.items()}, "values": values} for results, values in rounds] for name, rounds in names.items()} for build, names in done.items()}}, file, indent=1)
    print(f"  all of the rounds: {path}")


def check_lost_device():
    """A real one, by a dispatch without an end. Windows logs a driver error, which fails the run by itself: read the report"""
    set_output(FOLDER, "SDR", DRED)
    run_app([os.path.join(FOLDER, "TrackingTest.exe"), GPU, MODULE, "lose"], timeout=120, cwd=FOLDER)
    log = read_log(FOLDER)
    print("\n".join("  " + line for line in log.splitlines() if "Vulkan fault: " in line or "was lost (" in line))
    check("the report has the shader the GPU stopped in", re.search(r"1 of 3 operations done.*: FillBuffer, >Dispatch cs " + get_hash("EndlessCS") + ", FillBuffer", log), get_faults(log))


def get_alone():
    """TrackingTest.exe for the driver alone: in a folder without Luma's vulkan-1.dll, and AMD's driver must not see an exe path with another device"""
    alone = os.path.join(FOLDER, "alone")
    os.makedirs(alone, exist_ok=True)
    for file in ("TrackingTest.exe", "TrackingTest.pdb", *(name + ".spv" for name in ("TriangleVS", "TargetPS", "TwoTargetsPS", "PlainCS", "CornerHS", "CornerDS", "CornerGS", "TriangleAS", "TriangleMS"))):
        shutil.copy2(os.path.join(FOLDER, file), alone)
    return [os.path.join(alone, "TrackingTest.exe"), GPU, "none"]


def check_ways():
    """All of TestRestores' ways back from a pipeline to shader objects. What the driver does with one fails nothing, an invalid use does. After a crash or a hang another process goes on
    with the next step."""
    command, since = get_alone(), DriverErrors.get_time()
    ways, invalid, way, step = {}, [], 0, 0
    while True:
        if DriverErrors.read(since)[0]:
            check("the ways", False, f"a display driver logged an error, those from {way} on aren't run")
            break
        try:
            result = subprocess.run([*command, str(way), str(step)], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", timeout=30, cwd=os.path.dirname(command[0]), env=VALIDATED)
            output, code = result.stdout, result.returncode
        except subprocess.TimeoutExpired as error:
            output, code = error.output or "", None  # Text on Windows
        problems = [line.strip() for line in output.splitlines() if "FAIL" in line]
        if invalid := [line for line in problems if "FAIL validation" in line]:
            break
        last = None
        for last in re.finditer(r"way ([0-9]+), step ([0-9]), (.*), (bound|drawn|drawn and dispatched):(.*)$", output, re.MULTILINE):
            number, _, name, step_name, found = last.groups()
            ways.setdefault((int(number), name), {})[step_name] = re.sub(r"([0-9.]+) in 256 pixels of \S+ \S+ *", r"\1", found.strip())
        if code == 0:
            break
        if not last:
            check("the ways", False, f"nothing told from way {way}, step {step} on, exit code {code}: {problems}")
            break
        end = "HANG, ended after 30 s" if code is None else f"exit code 1: {problems}" if code == 1 else f"CRASH 0x{code & 0xFFFFFFFF:08X}"
        ways[int(last[1]), last[3]][last[4]] += end
        way, step = int(last[1]), int(last[2]) + 1
        if step == 3:
            way, step = way + 1, 0
    print("  back from a pipeline to shader objects without Luma (the pipeline writes 0.25, the game's shader 0.5, the clear 0):")
    for (number, name), steps in ways.items():
        found = set(steps.values())
        print(f"    {number:2} {name}: " + (found.pop() if len(found) == 1 and len(steps) == 3 else ", ".join(f"{step_name} {text}" for step_name, text in steps.items())))
    check("there are ways", len(ways) > 2, ways)
    check("they are valid", not invalid, invalid)


# MotionTest.exe's cases by the extension they need. A card that has it runs them.
MOTION_EXTENSIONS = {"VK_EXT_graphics_pipeline_library": ("a pipeline with its code in place of a module", "a pipeline linked from libraries"),
                     "VK_EXT_descriptor_buffer": ("refused: descriptor buffers",), "VK_EXT_multi_draw": ("several draws in one", "refused: the number of the draw in a multi draw"),
                     "VK_EXT_mesh_shader": ("refused: a mesh shader",), "VK_EXT_descriptor_heap": ("refused: descriptor heaps",),
                     "VK_EXT_device_generated_commands": ("refused: generated commands",),
                     "VK_EXT_shader_object": ("refused: shader objects",), "VK_EXT_vertex_input_dynamic_state": ("refused: its vertex input is dynamic",)}
NO_EXTENSION = {"amd": {"VK_EXT_multi_draw", "VK_EXT_descriptor_heap"}}  # What the card's driver may lack: more is a failure


def check_motion():
    """MotionTest.exe checks the motion vectors of its own draws by itself, then what they cost without the validation layer"""
    set_output(FOLDER, "SDR", DRED)  # A lost device is reported with its fault
    app = [os.path.join(FOLDER, "MotionTest.exe"), GPU, MODULE]
    with running(app, cwd=FOLDER, env=VALIDATED):
        wait_ready("the app did all its cases")
        patches = expect("the patched shaders", "mv_patches")
        devices, shaders = patches.get("devices", []), patches.get("shaders", [])
        if check("the device is Vulkan's", [device.get("api") for device in devices] == ["Vulkan"], devices):
            device = devices[0]
            check("its last frame", device["active"] and device["last_stats"]["draws"] == device["last_stats"]["matched"] == 1 and device["history_bytes"] > 0, device)
            check("one draw writes the masks", device["last_stats"]["reactive_draws"] == 1, device["last_stats"])
            check("its textures", [(texture["name"], texture["width"], texture["height"]) for texture in device["textures"]] == [(name, 64, 64) for name in ("mv_motion_vectors", "mv_device_depth", "mv_mask_draws", "mv_reactive", "mv_transparency")], device["textures"])
            check("the refusals", any("geometry shader" in reason for reason in device["refusals"]), device["refusals"])
        reads = (expect("the status", "status").get("vulkan") or {}).get("constant_reads") or {}
        check("the status tells how the constants are read", reads.get("from_copies", 0) > 0 and reads.get("from_mapped", 0) > 0 and reads.get("most_copies", 0) > 0 and reads.get("overflows") == 0, reads)
        check("the shaders", any(shader["patched"] for shader in shaders) and any("writes to memory" in shader.get("refusal", "") for shader in shaders), shaders)
        pixel = [shader for shader in shaders if shader["stage"].lower() in ("ps", "pixel")]
        check("the pixel shaders of the masks", {shader["patch"] for shader in pixel if shader["patched"]} == {"mask (alpha blended)", "mask (additive)", "mask (ONE / ONE)", "mask (premultiplied)", "game patch 0", "blended motion vectors", "motion vectors"} and any("no float4 color" in shader.get("refusal", "") for shader in pixel), pixel)
        passes = {entry.get("name"): entry["index"] for entry in list_calls()}
        if check("the masks are in the capture", "Reactive masks" in passes, passes):
            masks = texels("their target", index=passes["Reactive masks"])
            if masks is not None:
                check("the alpha of the draw", np.allclose(masks[0, 32, 44:60, :2], 0.25, atol=1 / 255) and not masks[0, 32, :44, :2].any(), masks[0, 32, :, 0])
        if check("the pass is in the capture", "Motion vectors" in passes, passes):
            vectors = texels("its target", index=passes["Motion vectors"])
            if vectors is not None:
                check("one object moves by 2 texels", np.allclose(np.abs(vectors[0, 24:40, 32, 0]), 2 / 64, atol=2 ** -15), vectors[0, 24:40, 32, 0])
            # As a game's MV Debug View shows it
            state = expect("the debug draw of it", "debug_draw", index=passes["Motion vectors"], options="abs=1")
            check("it's shown", state.get("shown") and not state.get("problem"), state)
            image = texels("it on screen", view="swapchain")
            if image is not None:
                is_texel("the object's motion on screen", image[0, 45, 80, :3], [encoded(2 / 64), 0, 0], tolerance=0.01)
    check_app()
    lines = [line.strip() for line in app_log]
    missing = {extension for extension in MOTION_EXTENSIONS if f"{extension}: no" in lines}
    check("the device's extensions are known", all(f"{extension}: yes" in lines for extension in MOTION_EXTENSIONS.keys() - missing) and missing <= NO_EXTENSION.get(GPU, set()), missing)
    skipped = {line for line in lines if line.startswith("skipped: ")}
    check("only their cases are skipped", skipped == {f"skipped: {case}, the device has no {extension}" for extension in missing for case in MOTION_EXTENSIONS[extension]}, skipped)
    not_run = [case for extension, cases in MOTION_EXTENSIONS.items() if extension not in missing for case in cases if not any(line.startswith("ok") and line.endswith(" " + case) for line in lines)]
    check("the others ran", not not_run, not_run)
    log = read_log(FOLDER)
    refused = "a pipeline gets none, it has a geometry shader"
    check("a refusal is logged once", log.count(refused) == 1, log.count(refused))
    for lost, shaders in {"more than 4 MB of a buffer": 2, "more than 4 MB of vertices": 1}.items():
        lines = [line for line in log.splitlines() if lost in line]
        check(f"{lost}: logged once for each vertex shader, with what is missing", len(lines) == shaders and all("what moves in there is missing from their vectors" in line for line in lines), lines)
    run_app([*app, "cost"], cwd=FOLDER)


# PassesTest.exe's refused passes, by what is wrong with them
REFUSED_PASSES = {
    "refused: missing": 'the pass has no buffer for "items"', "refused: overlapping": 'the buffer for "items" is also written by the pass',
    "refused: too long": 'the buffer for "written_texels" ends before the part the pass has of it', "refused: unusable": 'the buffer for "raw" wasn\'t created to be one',
    "refused: misaligned": 'the buffer for "raw" starts at 6657, and the device needs a multiple of', "refused: numbers": 'the buffer for "numbers" has another kind of numbers than the shader',
    "refused: no format": 'the buffer for "texels" has no format of texels', "refused: whole": 'the buffer for "items" has no size', "refused: written depth": '"source" is also written by the pass',
    "refused: output": "one of its outputs is also a target", "refused: no target": "the pass has no target", "refused: depth": "the depth target isn't a 2D depth target",
    "refused: vertex shader": 'the vertex shader writes "written_items", which only the pixel shader can', "refused: sampler": '"third_sampler" isn\'t one of the two samplers',
    "Luma MSAA Resolve": "the source isn't an image with samples"}


def check_passes():
    """PassesTest.exe compares the passes with buffers, depths, samplers and resolves with the CPU's by itself. Some of them run in its last frames."""
    set_output(FOLDER, "SDR")
    with running([os.path.join(FOLDER, "PassesTest.exe"), GPU, MODULE, *(["copied"] if MODE == "passescopied" else [])], cwd=FOLDER, env=VALIDATED):
        wait_ready("the app did all its cases")
        passes = {entry.get("name"): entry["index"] for entry in list_calls()}
        names = ["Luma MSAA Resolve", "PassesTest buffers", "PassesTest buffers compute", "PassesTest depth", "PassesTest samplers"]
        if check("the passes are in the capture", passes.keys() >= set(names), passes):
            check_buffer_views(passes)
            check_depths_and_samplers(passes)
    check_app()
    log = read_log(FOLDER)
    for name, reason in REFUSED_PASSES.items():
        found = log.count(f'Luma\'s pass "{name}" doesn\'t run, {reason}')
        check(f"{name}: the reason is logged once", found == 1, [line for line in log.splitlines() if name in line])
    found = log.count("a sampler for Luma's passes couldn't be made (its info has a chain)")
    check("a refused sampler is logged once", found == 1, found)


def check_passes_plain():
    """The frames of the app alone, for what is wrong without Luma too"""
    for options in ([], ["copied"]):
        run_app([os.path.join(FOLDER, "PassesTest.exe"), GPU, "plain", *options], cwd=FOLDER, env=VALIDATED)


def check_buffer_views(passes):
    i = np.arange(192)
    texels_read = np.stack([i / 255, i * 0 + 1, i * 0, i * 0 + 0.2], axis=-1)
    wanted = {"srv:2": 191 - i, "srv:3": texels_read, "srv:4": i ^ 0x55, "uav:1": i * 6 + 192, "uav:2": (i ^ 0x55) + 192, "uav:3": texels_read * 2}
    for name in ("PassesTest buffers", "PassesTest buffers compute"):
        index = passes[name]
        entry = details_of(name, index)
        views = [(kind, view["slot"], view["role"], view["type"], view["view_format"], view["view_size"][0]) for kind in ("srvs", "uavs") for view in entry.get(kind, [])]
        check(f"{name}: its buffers and its output", views == [
            ("srvs", 1, "items", "Buffer", "UNKNOWN", 6144), ("srvs", 2, "raw", "Buffer", "UNKNOWN", 768), ("srvs", 3, "texels", "Buffer", "R8G8B8A8_UNORM", 768), ("srvs", 4, "numbers", "Buffer", "R32_UINT", 768),
            ("uavs", 1, "written_items", "Buffer", "UNKNOWN", 768), ("uavs", 2, "written_raw", "Buffer", "UNKNOWN", 768), ("uavs", 3, "written_texels", "Buffer", "R32G32B32A32_FLOAT", 3072),
            ("uavs", 4, "written_image", "Texture2D", "R16G16B16A16_FLOAT", 16)], views)
        result = expect(f"{name}: its buffers and its output in one frame", "read_pass", index=index, reads=[*wanted, "uav:4"])
        reads = {read["read"]: read for read in result.get("reads", [])}
        for view, values in wanted.items():
            if check(f"{name}: {view} is read", "path" in reads.get(view, {}), reads.get(view)):
                found = Harness.luma.load_readback(reads[view]["path"])[0]
                is_texel(f"{name}: {view}'s values", found.reshape(values.shape) if found.size == values.size else found, values)
        if check(f"{name}: its output is read", reads.get("uav:4", {}).get("width") == 16, reads.get("uav:4")):
            output = np.stack([1 + i / 256, (191 - i) / 256, i / 255, (i ^ 0x55) / 256], axis=-1) / 2
            is_texel(f"{name}: its output's values", Harness.luma.load_readback(reads["uav:4"]["path"])[0].reshape(-1, 4)[:192], output)
    state = expect("the debug draw of a buffer", "debug_draw", index=passes["PassesTest buffers"], view="uav", slot=1)
    check("it says that a buffer isn't shown", "buffer" in (state.get("problem") or ""), state)
    expect("the debug draw off", "debug_draw", off=True)


def check_depths_and_samplers(passes):
    entry = details_of("the depth resolve", passes["Luma MSAA Resolve"], srvs={"slot": 0, "type": "Texture2D (4x MSAA)", "role": "depthMS"}, dsv={"format": "D32_FLOAT_S8X24_UINT"},
                       depth_stencil={"depth_enable": True, "depth_write": True, "depth_func": "ALWAYS", "stencil_enable": False})
    check("it has no color target", entry.get("rtvs") == [], entry.get("rtvs"))
    details_of("the pass that tests and reads a depth", passes["PassesTest depth"], srvs={"slot": 0, "role": "source"}, dsv={"format": "D32_FLOAT_S8X24_UINT"},
               depth_stencil={"depth_enable": True, "depth_write": False, "depth_func": "LESS", "stencil_enable": False})
    y, x = np.mgrid[0:16, 0:16]
    smallest = np.min([((x * 3 + y * 5 + sample * 7) % 16 + 0.5) / 16 for sample in range(4)], axis=0)
    for name in ("Luma MSAA Resolve", "PassesTest depth"):
        depth = texels(f"{name}: its depth", index=passes[name], view="depth")
        if depth is not None:
            is_texel(f"{name}: its depth's values", depth[0, :, :, 0], smallest)
    state = expect("the debug draw of a depth", "debug_draw", index=passes["PassesTest depth"], view="depth")
    check("it's shown", state.get("shown") and not state.get("problem"), state)
    expect("the debug draw off", "debug_draw", off=True)
    entry = details_of("the pass with samplers", passes["PassesTest samplers"])
    samplers = [(sampler["slot"], sampler["filter"], sampler["address"].split()[0]) for sampler in entry.get("samplers", [])]
    check("its samplers", samplers == [(0, "MIN_LINEAR_MAG_LINEAR_MIP_POINT", "WRAP"), (1, "MIN_POINT_MAG_POINT_MIP_POINT", "CLAMP"), (2, "MIN_POINT_MAG_POINT_MIP_POINT", "MIRROR")], samplers)


X86 = os.environ.get("LUMA_TEST_ARCH") == "x86"
PROVIDER = "DLSS-G" if "dlssg" in MODE else "XeSS-FG" if "xessfg" in MODE else "FSR FG"
PARTS = sys.argv[5:]  # The starts of the frame generation apps to do, all of them without any


def has_part(name):
    return not PARTS or name in PARTS


@contextlib.contextmanager
def frame_generation(name, *arguments, output="SDR", logged=(), unavailable=None, provider=PROVIDER, upscales=True, seconds=40, idle=MODE.endswith("idle"), **environment):
    """FrameGenerationTest.exe checks what each of its steps generates by itself. In the block it presents with the last one's state.
    `unavailable`: there is no provider, for this reason."""
    set_output(FOLDER, output, get_frame_generation(provider) + ("" if upscales else '[Luma.SuperResolution]\nProvider = "Off"\n'))
    if not idle:
        Harness.LIMIT_SECONDS = 150  # It presents once it has the focus, after the others that wait for it
    app_log.clear()
    hdr = {"LUMA_TEST_HDR": "1"} if output == "HDR10" else {"LUMA_TEST_SWITCHES": "1"} if is_hdr_on() and GPU == "nvidia" else {}
    with running([os.path.join(FOLDER, "FrameGenerationTest.exe"), GPU, "idle" if idle else "generates", MODULE, *arguments], cwd=FOLDER, quit_time=150,  # It goes on with two more devices then, and waits up to 120 s for the others' turns with the focus
                 env=dict(VALIDATED, **hdr, **({} if upscales else {"LUMA_TEST_NO_UPSCALER": "1"}), **environment, VK_KHRONOS_VALIDATION_DUPLICATE_MESSAGE_LIMIT="100")):
        wait_ready(f"{name}: the app did all its steps", seconds)
        if unavailable:
            reason = expect(f"{name}: the state for MCP", "fg_state").get("frame_generation", {}).get("unavailable_reason", "")
            check(f"{name}: the reason for the overlay and MCP", reason == f"{PROVIDER} isn't available, {unavailable}", reason)
        yield time.time()
    print("".join("  " + line for line in app_log))
    check_presents(name)
    for text in logged:
        check_logged(name, text)


def check_logged(name, text):
    log = read_log(FOLDER)
    check(f"{name}: the log has \"{text}\"", text in log, [line for line in log.splitlines() if "FG" in line or "Streamline" in line])


def check_compute_present(mode="compute", **options):
    name = f"a game that presents on a {mode} queue"
    with frame_generation(name, mode, **options, logged=[f"FG: {PROVIDER} started"], unavailable="the game presents from a queue without graphics"):
        read("the app's image without a provider", [0.25, 0.5, 0.75], tolerance=0.006, view="swapchain")
        log = read_log(FOLDER)
        count = log.count("the game presents from a queue without graphics")
        check(f"{name}: the reason is logged once", count == 1, count)
        check(f"{name}: Luma draws on the graphics queue", re.search(r"presents on a queue without graphics \(family [1-9]\), Luma draws on its graphics queue \(family 0\)", log))


def check_frame_rate(ready):
    """The app goes on presenting: twice as many frames are on screen"""
    time.sleep(max(0, ready + 1.2 - time.time()))  # The rate is the last second's, which the steps without generated frames must have left
    rate = expect("the status", "status").get("frame_pacing") or {}
    native, output = rate.get("native_fps", 0), rate.get("output_fps", 0)
    check("the frame rate, and with the generated frames", native > 0 and 1.8 < output / native < 2.2, rate)


def read_sdr_images():
    """The one without the UI goes through the same composition as the app's image: neither changes in SDR"""
    read("the image without the UI", [0x80 / 255, 0x40 / 255, 0x20 / 255], tolerance=0.006, view="registered:fg_composed_hudless")
    read("the app's image", [0.25, 0.5, 0.75], tolerance=0.006, view="swapchain")


def check_hdr10_plus(name, log):
    """Frame generation's old swapchain goes before the one that replaces it: the monitor's mode stays then"""
    events = re.findall(r"HDR10\+ Gaming is (asked|no longer asked)|Vulkan: \w+ swapchain \S+ (recreated|created)", log)
    events = [asked or created for asked, created in events]
    check(f"{name}: HDR10+ Gaming stays wanted while a swapchain is replaced", "asked" in events and "recreated" in events and
          ("no longer asked", "recreated") not in zip(events, events[1:]), events)


def check_fsrfg():
    for output in ("SDR", "HDR10"):
        if not has_part(output) or (output == "HDR10" and not has_hdr()):
            continue
        with frame_generation(output, "fsr", output=output, logged=["FG: FSR FG started"]) as ready:
            if output == "SDR":
                read_sdr_images()
                check_frame_rate(ready)
        log = read_log(FOLDER)
        # AMD's driver offers no HDR to a window on another GPU's display: SDR instead, whose levels the app checks then
        if GPU == "amd" and "the surface can't present HDR10" in log:
            print("  HDR10: the surface can't present it, SDR instead")
        elif output == "HDR10":
            check_logged(output, "presents HDR10")
            check_hdr10_plus(output, log)
        failed = [line for line in log.splitlines() if " failed (" in line]
        refused = ("composition couldn't be created, vkCreateRenderPass failed (-1)", "Luma's swapchain failed (-2), creating the game's")
        check(f"{output}: nothing failed in it but what the app refused", "FG FSR: " in log and len(failed) == 2 and all(text in line for text, line in zip(refused, failed)), failed)


def check_fsrfg_idle():
    """Not on AMD: these are devices with other extensions and queues, at the same path (make_folder in Runner.py)"""
    if has_part("id"):
        with frame_generation("a game with present ids", "fsr", "VK_KHR_present_id", unavailable="the game uses VK_KHR_present_id"):
            pass
    for mode in ("compute", "transfer"):
        if has_part(mode):
            check_compute_present(mode)
    library = os.path.join(FOLDER, "Luma", "Bin", "FidelityFXFG", "amd_fidelityfx_framegeneration_vk.dll")
    if has_part("version"):
        with open(library, "rb") as file:
            code = file.read()
        known, other = (struct.pack("<5I", 0xFEEF04BD, 0x10000, 4 << 16, 2 << 16 | build, 4 << 16) for build in (4555, 4556))  # VS_FIXEDFILEINFO
        check("the library has the version", code.count(known) == 1)
        with open(library, "wb") as file:
            file.write(code.replace(known, other))
        with frame_generation("another version of its library", "fsr", unavailable="amd_fidelityfx_framegeneration_vk.dll is version 4.0.2.4556, Luma knows 4.0.2.4555 only"):
            pass
    if has_part("nodll"):
        os.remove(library)
        with frame_generation("without its library", "fsr", unavailable="no amd_fidelityfx_framegeneration_vk.dll next to Luma"):
            pass


def check_latency_owner():
    """XeLL's while it generates on NVIDIA, Luma's pacer once it's turned off, and never Reflex, which doesn't see DXGI's presents. On AMD the pacer goes on beside XeLL, as on D3D"""
    for on in (True, False, True):
        name = "XeSS-FG" if on else "Off"
        expect(f"{name}: the toggle", "set_setting", name="Luma.FrameGeneration.Enabled", value=str(on).lower())
        wanted = "Frame generation's own" if on and GPU == "nvidia" else "Luma's frame pacer"
        activity, deadline = None, time.time() + 5
        while activity != wanted and time.time() < deadline:
            time.sleep(0.1)
            activity = (call("status").get("low_latency") or {}).get("activity")
        info = expect(f"{name}: the state for MCP", "fg_state").get("frame_generation", {})
        check(f"{name}: the state for MCP says the same", info.get("active_type") == "XeSS-FG" and info.get("generating") is on, info)
        check(f"{name}: who lowers the latency", activity == wanted, f"{activity} instead of {wanted}")


def check_xessfg():
    started = "FG: XeSS-FG started"
    for output in ("SDR", "HDR10"):
        if not has_part(output) or (output == "HDR10" and not has_hdr()):
            continue
        with frame_generation(output, "xess", output=output, logged=[started]) as ready:
            if output == "SDR":
                read_sdr_images()
                check_frame_rate(ready)
                check_latency_owner()
        if GPU == "amd" and "the surface can't present HDR10" in read_log(FOLDER):
            print("  HDR10: the surface can't present it, SDR instead")
        elif output == "HDR10":
            check_logged(output, "presents HDR10")
        errors = [line for line in read_log(FOLDER).splitlines() if "FG XeSS-FG: " in line and (" failed" in line or "couldn't" in line or "refused" in line)]
        check(f"{output}: nothing of XeSS-FG's failed", not errors, errors)
    if has_part("lost"):
        with frame_generation("a D3D12 device that is lost", "xesslost", logged=[started, "FG XeSS-FG: the GPU isn't done with the last frames", "FG XeSS-FG: a present failed"]):
            pass
    if has_part("colors"):
        check_colors()


def check_colors():
    """What the display gets through the provider's swapchain is what it gets through the driver's, bit for bit"""
    for output in ("SDR", "HDR10"):
        if output == "HDR10" and not has_hdr():
            continue
        for name, idle in (("provider", False), ("driver", True)):
            with frame_generation(f"{output}, the {name}'s swapchain", "colors", output=output, provider="Off" if idle else PROVIDER, idle=idle):
                pass
        for name in ("", "_srgb"):
            images = [os.path.join(FOLDER, f"colors_{source}{name}.bin") for source in ("provider", "driver")]
            if not all(os.path.exists(image) for image in images):
                check(f"{output}{name}: both images", False, images)
                continue
            data = [open(image, "rb").read() for image in images]
            headers = [struct.unpack("<4I", image[:16]) for image in data]
            check(f"{output}{name}: the color space, the format and the size are the driver's", headers[0] == headers[1], headers)
            wanted = 1000104008 if output == "HDR10" and not (GPU == "amd" and "the surface can't present HDR10" in read_log(FOLDER)) else 0  # VK_COLOR_SPACE_HDR10_ST2084_EXT
            check(f"{output}{name}: it's in {output}", headers[0][0] == wanted, headers[0])
            texels = [np.frombuffer(image, np.uint32, offset=16) & (0x3FFFFFFF if headers[0][1] else 0xFFFFFF) for image in data]  # Nothing shows the alpha
            same = texels[0].shape == texels[1].shape and np.array_equal(*texels)
            check(f"{output}{name}: every texel is the driver's", same, texels[0].shape == texels[1].shape and f"{np.count_nonzero(texels[0] != texels[1])} differ")
            check(f"{output}{name}: the scene is in it", len(np.unique(texels[0])) > 5, np.unique(texels[0])[:8])
            for image in images:
                os.remove(image)


def check_fg_measure():
    """Numbers, for a person: nothing else may run beside it"""
    for size in os.environ.get("LUMA_TEST_SIZES", "2560x1440,3840x2160").split(","):
        named = os.environ.get("LUMA_TEST_PROVIDERS")
        for provider in named.split(",") if named else ("Off", "FSR FG", "XeSS-FG", *(["DLSS-G"] if GPU == "nvidia" else [])):
            print(f"{size}, {provider}:")
            with frame_generation(f"{size}, {provider}", "measure", provider=provider, idle=provider == "Off", upscales=False, seconds=120, LUMA_TEST_SIZE=size):
                pass


def check_xessfg_idle():
    if has_part("id"):
        with frame_generation("a game with present ids", "xess", "VK_KHR_present_id", unavailable="the game uses VK_KHR_present_id"):
            pass
    for mode in ("compute", "transfer"):
        if has_part(mode):
            check_compute_present(mode)
    for library in ("libxell.dll", "libxess_fg.dll"):
        if has_part("nodll"):
            os.remove(os.path.join(FOLDER, "Luma", "Bin", "XeSS", library))
            with frame_generation(f"without {library}", "xess", unavailable=f"no {library} next to Luma"):
                pass


def check_dlssg():
    started, ended = "FG: DLSS-G started", "FG Streamline: shut down with its device"
    # Neither the game's nor a D3D device can use NGX then; the next devices only have DLSS
    if has_part("SDR"):
        with frame_generation("SDR", logged=[started, ended, "FG: DLSS-G isn't available, Streamline ran on another Vulkan device: restart the game"]) as ready:
            read_sdr_images()
            check_frame_rate(ready)
    if has_part("HDR10") and has_hdr():
        with frame_generation("HDR10", "once", output="HDR10", logged=[started, "presents HDR10"]):
            pass
    if has_part("other"):
        with frame_generation("with another swapchain", "other", logged=[started]):
            pass
    if has_part("stall"):
        with frame_generation("uneven frames", "stall", logged=[started], seconds=60 + int(os.environ.get("LUMA_TEST_SECONDS", 40))):
            pass
    # NGX of D3D11 is its own: Vulkan's ends with each device, and D3D11's goes on
    if has_part("d3d11dlss"):
        with frame_generation("with DLSS in D3D11", "d3d11dlss", logged=[started, ended]):
            pass


def check_dlssg_idle():
    reason = "the game uses VK_KHR_present_wait"
    if has_part("wait"):
        with frame_generation("a game that waits for presents", "VK_KHR_present_id", "VK_KHR_present_wait", logged=[reason], unavailable=reason):
            pass
    if has_part("compute"):
        check_compute_present()
    if has_part("d3d11"):
        os.remove(os.path.join(FOLDER, "Luma", "Bin", "Streamline", "sl.interposer.dll"))
        with frame_generation("without Streamline", "d3d11", logged=["Streamline didn't start"]):
            pass


def check_bridge():
    """Frame generation in the 64 bit helper, the one of a 32 bit game: each part is a start of the app"""
    argument = "bridgefsr" if PROVIDER == "FSR FG" else "bridgedlss"
    started = [f"FG: {PROVIDER} started", "FG bridge: the helper is ready"]
    helper, real = (os.path.join(FOLDER, name) for name in ("Luma-Upscaler.exe", "Real-Upscaler.exe"))

    def check_reason(name, wanted):
        info = expect(f"{name}: the state for MCP", "fg_state").get("frame_generation", {})
        reason = info.get("unavailable_reason", "")
        check(f"{name}: the reason for the overlay and MCP", wanted in reason and not info.get("generating"), info)

    if has_part("SDR"):
        with frame_generation("SDR", argument, logged=started, upscales=False, seconds=120) as ready:
            read_sdr_images()
            check_frame_rate(ready)
    # With the upscalers' helper beside it
    if has_part("HDR10") and has_hdr():
        with frame_generation("HDR10", argument, output="HDR10", logged=started, seconds=120):
            pass
        # AMD's driver offers no HDR to a window on another GPU's display
        if GPU == "amd" and "the surface can't present HDR10" in read_log(FOLDER):
            print("  HDR10: the surface can't present it, SDR instead")
        else:
            check_logged("HDR10", "presents HDR10")
    if has_part("id"):  # Tells nothing without what waits for them
        with frame_generation("a game with present ids", "bridgestarts", "VK_KHR_present_id", logged=started, upscales=False):
            pass
    if has_part("wait"):
        with frame_generation("a game that waits for presents", "VK_KHR_present_id", "VK_KHR_present_wait", unavailable="the game uses VK_KHR_present_wait", upscales=False, idle=True):
            pass
    for mode in ("compute", "transfer"):
        if has_part(mode):
            check_compute_present(mode, upscales=False, idle=True)
    if has_part("unshared"):
        name = "a depth that D3D doesn't have"
        with frame_generation(name, "bridgefails", upscales=False, LUMA_TEST_UNSHARED="1"):
            check_reason(name, "the device can't share depth of 640x360 with the 64 bit helper (VkFormat 58)")
    if any(map(has_part, ("version", "refuse", "old", "auto"))):
        os.replace(helper, real)
        shutil.copy2(os.path.join(FOLDER, "Fake-Upscaler.exe"), helper)
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "Core", "Effects", "FrameGeneration", "FGBridgeProtocol.hpp"), encoding="utf-8") as file:
        version = int(re.search(r"VERSION = (\d+);", file.read())[1])
    for mode, wanted in (("version", f"Luma-Upscaler.exe is of another Luma version (protocol {version + 1}, this one needs {version})"), ("refuse", f"{PROVIDER} refused to start, see Luma-FrameGeneration.log"),
                         ("old", "Luma-Upscaler.exe has no frame generation or stopped at once (exit code 1)")):
        if has_part(mode):
            name = f"the helper: {mode}"
            with frame_generation(name, "bridgefails", upscales=False, LUMA_TEST_HELPER=mode):
                check_reason(name, wanted)
    if has_part("auto"):
        name = "Auto, when DLSS-G can't start"
        with frame_generation(name, "bridgestarts", provider="Auto", logged=["FG: DLSS-G started", "DLSS-G could not start, using FSR FG"], upscales=False, LUMA_TEST_HELPER="refusedlss"):
            info = expect(f"{name}: the state for MCP", "fg_state").get("frame_generation", {})
            check(f"{name}: FSR FG runs", info.get("active_type") == "FSR FG" and info.get("generating"), info)
    if has_part("nodll"):
        os.remove(os.path.join(FOLDER, "Luma", "Bin", "FidelityFXFG", "amd_fidelityfx_framegeneration_dx12.dll"))
        with frame_generation("without its library", unavailable="Luma-Upscaler.exe or its files are missing", upscales=False, idle=True):
            pass


# What each provider refuses, of what DXVK uses
WAITS = ("VK_KHR_present_wait", "VK_KHR_present_wait2", "VK_EXT_present_timing", "VK_EXT_swapchain_maintenance1", "VK_KHR_swapchain_maintenance1")
BRIDGE_REFUSED = (*WAITS, "VK_KHR_shared_presentable_image", "VK_GOOGLE_display_timing")
REFUSED = dict.fromkeys(("DLSS-G", "FSR FG"), BRIDGE_REFUSED) if X86 else {"DLSS-G": WAITS, "FSR FG": (*WAITS, "VK_KHR_present_id", "VK_KHR_present_id2", "VK_EXT_full_screen_exclusive", "VK_NV_low_latency2")}
REFUSED["XeSS-FG"] = REFUSED["FSR FG"]


def get_used_extensions(log):
    """Of the app's devices. AMD's driver makes one to present, with the system's DXGI, which DXVK logs in the same file: Luma hides nothing from it"""
    used, extensions, is_drivers = set(), None, False
    for line in log.splitlines():
        if "Adapter is not a DXVK adapter" in line:
            is_drivers = True
        elif line.startswith("info:  Enabled instance extensions:"):
            extensions = None
        elif line.startswith("info:  Creating device:"):
            extensions = set() if is_drivers else used
            is_drivers = False
        elif extensions is not None and (extension := re.match(r"info:\s+(VK_\w+)$", line)):  # Not the features it lists after them, which end with a colon
            extensions.add(extension[1])
    check("DXVK's log has the app's device", "VK_KHR_swapchain" in used, used)
    return used


def check_presents(name):
    """Luma's waits for FSR's library end by themselves, with a warning"""
    waits = [line for line in read_log(FOLDER).splitlines() if "a submission waits for one that never came" in line or "images were never presented" in line]
    check(f"{name}: nothing waited for what never came", not waits, waits)


def check_dxgi_output(name, is_used):
    """Whether Luma presents through DXGI, with the driver told of DXVK: that's what its HDR breaks with, and what it's fast with"""
    log = read_log(FOLDER)
    check(f"{name}: " + ("Luma presents through DXGI" if is_used else "the driver presents, or a provider"), ("through DXGI, NVIDIA's driver" in log) == is_used)
    if is_used:
        check(f"{name}: the driver is told that the engine is DXVK", "isn't told that the engine is DXVK" not in log)


def check_dxvk_output():
    """DxvkFrameGenerationTest.exe checks the colors, the order and what its window goes through"""
    environment = get_dxvk_environment(GPU, FOLDER, VK_INSTANCE_LAYERS="VK_LAYER_LUMA_present")
    for output in ("SDR", "HDR10", "scRGB"):
        if output != "SDR" and not has_hdr():
            continue
        set_output(FOLDER, output, get_frame_generation("Off"))
        app_log.clear()
        with running([os.path.join(FOLDER, "DxvkFrameGenerationTest.exe"), MODULE, "output", output], cwd=FOLDER, env=environment, quit_time=60):
            wait_ready(f"{output}: the app did all its steps", 90)
        check_app()
        used = get_used_extensions(check_dxvk_log(FOLDER))
        check(f"{output}: DXVK uses none of what Luma's swapchain can't do", not used & set(REFUSED["FSR FG"]), used & set(REFUSED["FSR FG"]))
        check_presents(output)
        check_dxgi_output(output, True)
        errors = [line for line in read_log(FOLDER).splitlines() if "DXGI output: " in line and "the display didn't take a frame" not in line]  # Which a queue that stands still can cause
        lost = {"a present failed (0x887A0005": 4 if output == "SDR" else 1} | ({"its D3D12 device was lost between two frames": 2, "a frame didn't end": 1} if output == "SDR" else {})
        found = {text: sum(text in line for line in errors) for text in lost}
        check(f"{output}: only the devices the app loses fail", found == lost and len(errors) == sum(lost.values()), errors)
    set_output(FOLDER, "SDR")
    with running([os.path.join(FOLDER, "DxvkFrameGenerationTest.exe"), MODULE, "windows", "SDR"], cwd=FOLDER, env=environment):
        wait_ready("two windows: the app did all its steps", 60)
    check_app()


def check_dxvk_reshade():
    """ReShade is a layer of Vulkan's there, which only gets what the driver's swapchain presents"""
    set_output(FOLDER, "SDR", get_frame_generation("Off"))
    with running([os.path.join(FOLDER, "DxvkFrameGenerationTest.exe"), MODULE, "off"], cwd=FOLDER, env=get_dxvk_environment(GPU, FOLDER, VK_INSTANCE_LAYERS="VK_LAYER_LUMA_present")):
        wait_ready("the app did all its steps", 60)
    check_app()
    check_dxgi_output("with ReShade", False)
    check_logged("with ReShade", "isn't told that the engine is DXVK")
    check_logged("with ReShade", "its Vulkan layer is below Luma")


def check_dxvk_frame_generation():
    """DxvkFrameGenerationTest.exe checks what each of its steps presents by itself. DXVK uses every extension it finds: those a provider refuses are
    hidden, and only while frame generation is on"""
    environment = get_dxvk_environment(GPU, FOLDER, VK_INSTANCE_LAYERS="VK_LAYER_LUMA_present")

    def run(name, provider, mode, hidden, config="", output=()):
        environment["DXVK_CONFIG"] = config
        set_output(FOLDER, "SDR", get_frame_generation(provider))
        app_log.clear()
        with running([os.path.join(FOLDER, "DxvkFrameGenerationTest.exe"), MODULE, mode, *output], cwd=FOLDER, env=environment):
            wait_ready(f"{name}: the app did all its steps", 120 if X86 else 60)
            if mode not in ("off", "later", "laterdevice"):
                check_frame_rate(time.time())
        check_app()
        used = get_used_extensions(check_dxvk_log(FOLDER))
        check_presents(name)
        print("  DXVK's log names: " + " ".join(sorted(extension for extension in REFUSED["FSR FG"] if extension in used)))
        check(f"{name}: DXVK uses none of what the providers refuse", not used & set(hidden), used & set(hidden))
        check_dxgi_output(name, bool(output))
        return used

    own = ("SDR",) if GPU == "nvidia" else ()  # Luma's swapchain of DXGI's, where the driver is told of DXVK
    own_hidden = REFUSED["FSR FG"] if own else ()
    # Only Streamline can't have a second device: the helper is as FSR's
    run(PROVIDER, PROVIDER, "xess" if PROVIDER == "XeSS-FG" else "fsr" if PROVIDER == "FSR FG" or X86 else "dlssg", REFUSED[PROVIDER])
    check_logged(PROVIDER, f"FG: {PROVIDER} started")
    if GPU == "nvidia":  # So that the driver's swapchain has HDR where the provider's can't be made
        check_logged(PROVIDER, "isn't told that the engine is DXVK")
    if X86:
        check_logged(PROVIDER, "FG bridge: the helper is ready")
        check_logged(PROVIDER, "isn't told that the engine is DXVK" if GPU == "nvidia" else "FG bridge: the helper is ready")
        run("later", "Off", "later" if own else "laterdevice", own_hidden, output=own)
    elif GPU == "nvidia" and PROVIDER == "DLSS-G":
        check_logged(PROVIDER, "DXVK shows the game the NVIDIA GPU as such")
        # FSR's and XeSS's libraries aren't in the folder, so theirs stay (SwapchainTest has the rest)
        run("Auto", "Auto", "dlssg", REFUSED["DLSS-G"], "dxgi.hideNvidiaGpu = False")  # Else Streamline finds no NVIDIA GPU in DXVK's dxgi.dll
        check_logged("Auto", "FG: DLSS-G started")
        check("Auto: DXVK's option is left alone", "DXVK shows the game" not in read_log(FOLDER))
        run("hidden", "DLSS-G", "off", (), "dxgi.hideNvidiaGpu = True")  # The user's own word. The instance is made before that's known, so the driver isn't told of DXVK.
        check_logged("hidden", "DXVK hides the NVIDIA GPU from Streamline (dxgi.hideNvidiaGpu)")
        run("later, from Auto", "Auto", "later", REFUSED["DLSS-G"])  # Its last device is made with DLSS-G picked
        check_logged("later, from Auto", "DLSS-G isn't available, it was picked after the game's start: restart the game")
        run("later, from Off", "Off", "later", own_hidden, "dxgi.hideNvidiaGpu = False", own)  # The driver knows of DXVK, which DLSS-G hangs with
    used = run("off", "Off", "off", own_hidden, output=own)
    waits = {"VK_KHR_present_wait", "VK_KHR_present_wait2"}
    offered = {extension for extension in waits if any(line.strip() == f"the driver has {extension}" for line in app_log)}
    check("off: DXVK waits for its presents where the driver lets it", bool(used & waits) == (bool(offered) and not own), f"the driver has {offered}, DXVK uses {used & waits}")


def check_dxvk_vsync():
    """Only the steps in which DXVK makes its swapchains again, for VSync and new sizes, under the validation layer: the app ends before a call that uses what is gone or in use"""
    generates = not MODE.startswith("dxvkoff")
    set_output(FOLDER, "SDR", get_frame_generation("FSR FG" if generates else "Off"))
    environment = get_dxvk_environment(GPU, FOLDER, VK_INSTANCE_LAYERS="VK_LAYER_LUMA_present", DXVK_DEBUG="validation", VK_KHRONOS_VALIDATION_VALIDATE_SYNC="1",
                                       VK_KHRONOS_VALIDATION_THREAD_SAFETY="1", VK_KHRONOS_VALIDATION_DUPLICATE_MESSAGE_LIMIT="1000")
    with running([os.path.join(FOLDER, "DxvkFrameGenerationTest.exe"), MODULE, re.match(r"dxvk((off)?vsync\d+)", MODE)[1], *([] if generates or GPU != "nvidia" else ["SDR"])], cwd=FOLDER, env=environment):
        wait_ready("the app did all its steps", 60)
    check_app()
    check_presents(MODE)
    if text := {"fsr": "SR: Vulkan FSR 3 makes 640x360", "taa": "SR: Vulkan FSR 3 not available"}.get(re.sub(r"dxvk(off)?vsync\d+", "", MODE)):
        check("the upscaler isn't DLSS", text in read_log(FOLDER), [line for line in read_log(FOLDER).splitlines() if "SR:" in line])
    devices = re.findall(r"(?m)Vulkan: (?:instance|device) 0x.* (?:created|released) .*$", read_log(FOLDER))
    check("Luma follows the app's two devices, not what is made in vkCreateSwapchainKHR", [sum(re.search(text, line) is not None for line in devices) for text in ("instance .* created", "device .* created", "device .* released")] == [2, 2, 2], devices)
    check_dxvk_log(FOLDER)
    # DXVK's messenger is the instance's, so what the device's end tells is in it too. FSR leaks a semaphore per image of each of its swapchains. The limit above is that of their names too.
    with open(os.path.join(FOLDER, "DxvkFrameGenerationTest_dxgi.log"), encoding="utf-8", errors="replace") as file:
        messages = re.findall(r"(?m)^err:\s+(\S+) \(0x[0-9a-f]+\)\n(.*(?:\n(?!err:\s+\S+ \(0x)err:.*)*)", file.read())
    check("the validation layer ran", messages or not generates, "not even FSR's own errors are in DXVK's log")
    leaked = "VUID-vkDestroyDevice-device-05137"
    others = [(name, text) for name, text in messages if not (name == "VUID-vkCmdDispatch-OpImageWrite-08795" and 'variable "rw_output"' in text)
              and not (name == leaked and int(re.search(r"has (\d+) leaked", text)[1]) == text.count("[AMD FSR FrameRenderedSemaphore "))]
    print(f"  {len(messages)} validation errors, {len(messages) - len(others)} of them FSR's known ones")
    check("no other validation errors", not others, others[:3])


CHECKS = {"d3d9": check_d3d9, "d3d9amd": check_d3d9, "d3d9old": check_d3d9, "d3d9publishing": check_d3d9_publishing} | dict.fromkeys(("classic", "modern", "upgraded", "upgradedmodern"), check_native) | {
    "publishing": check_publishing, "effects": check_effects, "uploads": check_uploads, "variants": check_variants, "replaced": check_replaced, "replacedpublishing": check_replaced, "readback": check_readback, "readbackpublishing": check_readback, "tracking": check_tracking, "trackingdred": check_tracking_dred, "drawcost": check_draw_cost, "cost": check_cost, "lostdevice": check_lost_device, "ways": check_ways, "motion": check_motion, "passes": check_passes, "passescopied": check_passes, "passesplain": check_passes_plain, "latency": check_latency, "latencygame": check_latency, "latencyids": check_latency, "display": check_display, "displaypublishing": check_display_publishing, "surface": check_surface, "reshade": check_reshade, "reshadelayer": check_reshade, "reshadereal": check_reshade,
    "dlssg": check_dlssg, "dlssgidle": check_dlssg_idle, "fsrfg": check_fsrfg, "fsrfgidle": check_fsrfg_idle, "xessfg": check_xessfg, "xessfgidle": check_xessfg_idle, "fgmeasure": check_fg_measure, "dxvkxessfg": check_dxvk_frame_generation, "split": check_split, "recipes": check_recipes, "recipesobjects": check_recipes, "recipespublishing": check_recipes_publishing,
    "bridgedlssg": check_bridge, "bridgefsrfg": check_bridge,
    "dxvkoutput": check_dxvk_output, "dxvkreshade": check_dxvk_reshade, "dxvkdlssg": check_dxvk_frame_generation, "dxvkfsrfg": check_dxvk_frame_generation, "dxvkoffvsync30": check_dxvk_vsync, "dxvkvsync30": check_dxvk_vsync, "dxvkvsync30fsr": check_dxvk_vsync, "dxvkvsync30taa": check_dxvk_vsync, "dxvkvsync5": check_dxvk_vsync}
CHECKS.get(MODE, check_dxvk)()
check_splits()
finish()
