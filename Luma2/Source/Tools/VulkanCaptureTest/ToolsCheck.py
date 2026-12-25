"""Runs VulkanToolsTest.exe with Luma and checks what the development tools do with the harder kinds of passes, and what they refuse.

Usage: ToolsCheck.py <luma_mcp.py> <build folder> nvidia|amd tools|layer|debug|queues
tools: every pass, in a Vulkan 1.3 app that has Luma's vulkan-1.dll. layer: a 1.0 app that has Luma as a Vulkan layer.
queues: an app that presents on a queue without graphics, with composition (SDR and HDR10) and without.
debug: Luma's validation settings, in three starts, each from a folder of its own.
"""
import contextlib
import json
import os
import re
import shutil
import sys
import time

# Before the bridge's code is loaded: where it keeps golden images and replay cases
FOLDER, GPU, MODE = sys.argv[2:5]
KEPT = os.path.join(FOLDER, f"{GPU}-{MODE}-kept")
os.environ["LUMA_BASELINES"] = os.path.join(KEPT, "baselines")
os.environ["LUMA_REPLAY_CASES"] = os.path.join(KEPT, "cases")

shutil.rmtree(os.environ["LUMA_BASELINES"], ignore_errors=True)  # The last run's

import Harness
from Harness import app_log, check, details_of, displayed, encoded, expect, failures, fails, finish, is_hdr_on, luma, make_run_folder, own_shaders, read, read_log, running, shown, skip, tell, texels

import numpy as np

FILES = [os.path.join(FOLDER, "VulkanToolsTest.exe"), os.path.join(FOLDER, "Luma2", "vulkan-1.dll")]
RUN = make_run_folder(os.path.join(FOLDER, f"{GPU}-{MODE}"), FILES)
EXE, DLL = (os.path.join(RUN, os.path.basename(file)) for file in FILES)
SHADERS = ("FullscreenVS", "MsaaPS", "SubFirstPS", "SubSecondPS", "LostPS", "ResolvedPS", "ExtendedPS", "PresentPS", "SecondaryFirstPS", "SecondaryLastPS", "SecondaryCS",
           "QueryPS", "QueriedFirstPS", "QueriedLastPS", "BufferCS", "SuspendedPS", "IntegerPS", "SignedPS", "IntegerMsaaPS",
           "StencilPS", "ObjectPS", "ObjectCS", "GeneratedCS", "PickedCS", "DepthCS", "RayGen", "InputsPS", "InputsCS", "PushedPS", "LatePS")
hashes = own_shaders(FOLDER, RUN, SHADERS)
by_name = {shader: value for value, shader in hashes.items()}
CLASSIC_CALLS = ["MsaaPS", "SubFirstPS", "SubSecondPS", "LostPS", "ResolvedPS"]
PICKS = GPU == "nvidia"  # AMD's driver has no pipelines the GPU picks
TOOLS_CALLS = ["ExtendedPS", "SecondaryFirstPS", "SecondaryLastPS", "SecondaryCS", "QueryPS", "QueriedFirstPS", "QueriedLastPS", "BufferCS", "SuspendedPS", "IntegerPS",
               "SignedPS", "SignedPS", "SignedPS", "IntegerMsaaPS", "StencilPS", "ObjectPS", "ObjectPS", "ObjectCS", "GeneratedCS", *(["PickedCS"] if PICKS else []), "RayGen",
               "vkCmdClearColorImage", "InputsPS", "InputsPS", "PushedPS", "LatePS", "InputsCS", "InputsCS",
               "vkCmdCopyBuffer", "vkCmdCopyBufferToImage", "vkCmdCopyImage", "vkCmdBlitImage", "vkCmdClearColorImage", "vkCmdResolveImage2"]
LAST_CALLS = ["vkCmdClearDepthStencilImage", "PresentPS", "PresentPS", "DepthCS", "DisplayComposition", "DisplayComposition", "Present"]  # Luma's composition, for each window
IMAGES = ([0.75, 0.5, 0.25], [0.25, 0.5, 0.75])  # The two windows'


def texel(name, wanted, x=5, y=7, **args):
    image = texels(name, **args)
    if image is not None:
        found = image[0, y, x, :len(wanted)]
        check(name + "'s values", tuple(found) == tuple(wanted), found)


def calls_of(name):
    """The calls of a new capture, by the shader's name (or a call's)"""
    expect(name, "trace_capture")
    entries = expect(name + "'s list", "trace_list", limit=200).get("entries", [])
    return [hashes.get(entry.get("hash"), entry.get("name") or entry["type"]) for entry in entries], entries


def check_classic(depth_resolves):
    """The passes of the 1.0 app too"""
    read("the average of a multisampled target's samples", [1.5, 0.5, 0.25, 1], hash=by_name["MsaaPS"])
    if depth_resolves:
        read("a multisampled depth", [0.25], hash=by_name["MsaaPS"], view="depth")
    else:
        fails("a multisampled depth on a 1.0 device", "and the game asks for an older one", "read_resource", hash=by_name["MsaaPS"], view="depth")
    read("the first subpass' target", [0.25, 0, 0, 1], hash=by_name["SubFirstPS"])
    read("the second subpass' target", [0.5, 0, 0, 2], hash=by_name["SubSecondPS"])
    fails("a subpass that loses an attachment", "doesn't preserve an attachment of an earlier one", "read_resource", hash=by_name["LostPS"])
    fails("a subpass that resolves", "several subpasses and resolves in one of them", "read_resource", hash=by_name["ResolvedPS"])


def refused(name, problem, **args):
    """Asks for a view that can't be shown: the reply says why, and the game's image stays"""
    state = expect(name, "debug_draw", **args)
    if check(name + "'s problem", not state.get("shown") and problem in (state.get("problem") or ""), state):
        read(name + " leaves the game's image", IMAGES[0], tolerance=0.003, view="swapchain")


def check_trace(index):
    """What a capture says about the calls it can't, or couldn't, always describe"""
    details_of("the multisampled draw", index["MsaaPS"], rtvs={"format": "R16G16B16A16_FLOAT", "type": "Texture2D (4x MSAA)"})
    details_of("the first secondary draw", index["SecondaryFirstPS"], cbs={"slot": 0, "stage": "PS"}, srvs={"slot": 1})
    details_of("the buffers' dispatch", index["BufferCS"], draw={"dispatch": [8, 1, 1]}, srvs={"slot": 3})
    details_of("the shader object's draw", index["ObjectPS"], draw={"vertex_count": 3}, rtvs={"format": "R16G16B16A16_FLOAT"})
    details_of("the shader object's dispatch", index["ObjectCS"], draw={"dispatch": [8, 8, 1]}, uavs={"slot": 2})
    details_of("the rays", index["RayGen"], draw={"dispatch": [64, 64, 1]})
    details_of("the generated dispatch", index["GeneratedCS"], uavs={"slot": 2})


def check_readbacks(index):
    check_classic(depth_resolves=True)
    texel("an image a compute shader of a secondary command buffer wrote", [5, 7, 1, 1], hash=by_name["SecondaryCS"], view="uav", slot=2)
    fails("a secondary command buffer's draw before the last one", "1 later draws or clears", "read_resource", hash=by_name["SecondaryFirstPS"])
    read("a secondary command buffer's last draw", [0.25 + 1, 0.5, 0.25, 1], hash=by_name["SecondaryLastPS"])
    read("a multisampled texture a secondary draw reads", [1.5, 0.5, 0.25, 1], hash=by_name["SecondaryFirstPS"], view="srv", slot=1)
    fails("constants without a slot", "pass 'slot'", "read_cbuffer", hash=by_name["SecondaryFirstPS"])
    constants = expect("a secondary draw's constants", "read_cbuffer", hash=by_name["SecondaryFirstPS"], slot=0)
    check("a secondary draw's constants' values", constants.get("rows", [""])[0].startswith("c0: 0.5 0.25 0.125 0.5 |"), constants)
    read("the only draw of a query", [0.125, 0, 0, 1], hash=by_name["QueryPS"])
    fails("a query's draw before the last one", "1 later draws or clears", "read_resource", hash=by_name["QueriedFirstPS"])
    read("a query's last draw", [0.75, 0, 0, 1], hash=by_name["QueriedLastPS"])
    fails("a pass with extensions", "it uses extensions", "read_resource", hash=by_name["ExtendedPS"])
    fails("a suspended pass", "it's suspended or resumed", "read_resource", hash=by_name["SuspendedPS"])
    fails("a depth on a queue without graphics", "can't be copied on a queue without graphics", "read_resource", hash=by_name["DepthCS"], view="srv", slot=1)
    texel("an image the compute queue wrote", [0.25, 0, 0, 1], hash=by_name["DepthCS"], view="uav", slot=2)
    for name, view, slot, wanted in (("a storage buffer", "srv", 3, [5, 10, 3, 4]), ("a written storage buffer", "uav", 4, [10, 20, 6, 8]),
                                     ("a texel buffer", "srv", 5, [5, 10, 3, 4]), ("a written texel buffer", "uav", 6, [6, 11, 4, 5])):
        result = expect(name, "read_resource", hash=by_name["BufferCS"], view=view, slot=slot)
        if result:
            values = luma.load_readback(result["path"])[0].reshape(-1)
            if result["format"] == "R32_UINT":  # Of a structured buffer, whose fields have no format
                values = values.astype(np.uint32).view(np.float32)
            check(name + "'s values", tuple(values[20:24]) == tuple(wanted), (values[:24], result))
    read("an integer target", [7], hash=by_name["IntegerPS"])
    read("a stencil", [5], hash=by_name["StencilPS"], view="stencil")
    read("the depth next to it", [0.25], hash=by_name["StencilPS"], view="depth")
    read("a shader object's target", [6, 0, 0, 2], hash=by_name["ObjectPS"], instance=1)
    texel("a shader object's image", [5, 7, 2, 1], hash=by_name["ObjectCS"], view="uav", slot=2)
    texel("a generated dispatch's image", [5, 7, 3, 1], hash=by_name["GeneratedCS"], view="uav", slot=2)
    if PICKS:
        texel("the image of a dispatch whose pipeline the GPU picks", [5, 7, 5, 1], hash=by_name["PickedCS"], view="uav", slot=2)
    fails("a ray tracing call's image", "runs shaders Luma only lists (ray tracing)", "read_resource", index=index["RayGen"], view="uav", slot=2)
    reads = expect("a secondary draw's views of one frame", "read_pass", hash=by_name["SecondaryFirstPS"], reads=["srv:1", "cb:0"]).get("reads", [])
    check("a secondary draw's views are all read", len(reads) == 2 and not any("error" in entry for entry in reads), reads)
    for place in range(2):
        read(f"the swapchain at {place} of the present", IMAGES[place], tolerance=0.003, view="swapchain", slot=place)
    fails("a swapchain the present doesn't have", "the present has 2 swapchains", "read_resource", view="swapchain", slot=2)
    fails("a secondary draw's target with them", "1 later draws or clears", "read_pass", hash=by_name["SecondaryFirstPS"], reads=["srv:1", "rtv:0"])


def check_composition(entries):
    """Luma's own draw to each window, which the tools read as they read a call of the game's"""
    calls = [entry["index"] for entry in entries if entry.get("name") == "DisplayComposition"]
    for place, call in enumerate(calls):
        name = f"composition {place}"
        details_of(name, call, draw={"vertex_count": 4}, rtvs={"slot": 0}, srvs={"slot": 0}, samplers={"slot": 0})
        read(f"{name}'s game image", IMAGES[place], tolerance=0.003, index=call, view="srv", slot=0)
        read(f"{name}'s target", IMAGES[place], tolerance=0.003, index=call)
        reads = expect(f"{name}'s views of one frame", "read_pass", index=call, reads=["srv:0", "rtv:0"]).get("reads", [])
        check(f"{name}'s views are both read", len(reads) == 2 and not any("error" in entry for entry in reads), reads)
        slots = {entry.get("resource"): entry.get("slot") for entry in expect(name, "trace_get", index=call).get("cbs", []) if entry.get("space") == 7}
        check(f"{name}'s constant buffers", "LumaComposition" in slots, slots)
        constants = expect(f"{name}'s constants", "read_cbuffer", index=call, slot=slots.get("LumaComposition", 0), space=7)
        dwords = re.findall("0x(\\w+)", constants.get("rows", [""])[0])
        # LumaCompositionData: sRGB, the stages, a game image of the window's size
        check(f"{name}'s constants' values", constants.get("resource") == "LumaComposition" and dwords[:1] == ["00000002"] and dwords[2:4] == ["3F800000"] * 2, constants)
        state = expect(f"{name}'s target to show", "debug_draw", index=call)
        check(f"{name}'s target is shown", state.get("shown") and not state.get("problem"), state)
        expect("the debug draw off", "debug_draw", off=True)


def check_debug_draw(index):
    plain = "tonemap=0,auto_gamma=0,linear_to_gamma=0,gamma_to_linear=0"
    state = expect("the debug draw's state", "debug_draw")
    check("nothing is shown at first", state.get("active") is False and state.get("shown") is False and state.get("options", {}).get("tonemap") == 1, state)
    fails("an option that isn't", "isn't an option", "debug_draw", options="nonsense=1")
    fails("a call without a shader", "isn't a call of a shader", "debug_draw", index=index["Present"])
    fails("a ray tracing call to show", "runs shaders Luma only lists (ray tracing)", "debug_draw", index=index["RayGen"], view="uav", slot=2)
    shown("a subpass' target", [encoded(0.25), 0, 0], hash=by_name["SubFirstPS"], options=plain)
    shown("a target by its call's index", [encoded(0.5), 0, 0], index=index["SubSecondPS"])
    # What's refused changes nothing
    kept = expect("the target before what's refused", "debug_draw")
    fails("a target with an option that isn't", "isn't an option", "debug_draw", index=index["MsaaPS"], options="invert_colors=1,nonsense=1")
    fails("a texture that isn't an address", "isn't a resource's address", "debug_draw", resource="the first one")
    fails("nothing with an option that isn't", "isn't an option", "debug_draw", off=True, options="nonsense=1")
    state = expect("the target after it", "debug_draw")
    check("the target and its options are kept", state == kept and state.get("shown"), (kept, state))
    shown("its inverted colors", [encoded(0.5), 1, 1], index=index["SubSecondPS"], options="invert_colors=1")
    state = shown("a multisampled target", [0, encoded(0.5), encoded(0.75)], index=index["MsaaPS"], options="invert_colors=1,saturate=1")
    check("the multisampled target's format", state.get("format") == "R16G16B16A16_FLOAT" and state.get("size") == [64, 64, 1, 1], state)
    expect("the options back", "debug_draw", options="invert_colors=0,saturate=0")
    shown("a depth", [encoded(0.25)] * 3, index=index["StencilPS"], view="depth")
    shown("a compute shader's image", [1, 1, 1], index=index["ObjectCS"], slot=2, options="show_alpha=1")
    expect("the option back", "debug_draw", options="show_alpha=0")
    # Integers are shown divided by 255
    state = shown("a stencil", [encoded(5 / 255)] * 3, index=index["StencilPS"], view="stencil")
    check("the stencil's format", state.get("format") == "R8_UINT", state)
    shown("an integer target", [encoded(7 / 255), 0, 0], index=index["IntegerPS"])
    shown("a multisampled integer target's first sample", [encoded(51 / 255), 0, 0], index=index["IntegerMsaaPS"])
    for instance, bits in enumerate((8, 16, 32)):
        name = f"a signed target of {bits} bits"
        shown(name, [0, encoded(102 / 255), 0], hash=by_name["SignedPS"], instance=instance, options="abs=0")
        state = shown(name + ", absolute", [encoded(value / 255) for value in (51, 102, 3)], hash=by_name["SignedPS"], instance=instance, options="abs=1")
        check(name + "'s format", state.get("format") == "_".join(("".join(f"{channel}{bits}" for channel in "RGBA"), "SINT")), state)
    expect("the option back", "debug_draw", options="abs=0")
    shown("a target of floats after them", [encoded(0.5), 0, 0], index=index["SubSecondPS"])
    shown("an image the compute queue wrote", [encoded(0.25), 0, 0], index=index["DepthCS"], view="uav", slot=2)
    shown("a target after the other queue's", [encoded(0.5), 0, 0], index=index["SubSecondPS"])
    refused("a buffer", "it's a buffer", index=index["BufferCS"], view="uav", slot=4)
    refused("a view that isn't bound", "the call has no srv at slot 9", index=index["SecondaryFirstPS"], view="srv", slot=9)
    refused("a secondary command buffer's draw", "secondary command buffer's render pass, which can't be split", index=index["SecondaryLastPS"])
    refused("a query's draw", "in a query, which can't be split", index=index["QueryPS"])
    refused("a pass that can't be split", "it uses extensions", index=index["ExtendedPS"])
    refused("a depth on the compute queue", "can't be copied on a queue without graphics", index=index["DepthCS"], view="srv", slot=1)
    target = expect("a target's id", "trace_get", index=index["SubSecondPS"]).get("rtvs", [{}])[0].get("resource")
    shown("a texture by its id", [encoded(0.5), 0, 0], resource=target)
    state = expect("the debug draw off", "debug_draw", off=True)
    check("the debug draw is off", state.get("active") is False, state)
    read("the game's image after the debug draw", IMAGES[0], tolerance=0.003, view="swapchain")


PRESENT = """#include "Includes/Common.hlsl"
struct Push { float4 tint; };
[[vk::push_constant]] Push push;
float4 main() : SV_Target0 { return float4(push.tint.r, LumaSettings.DevSetting01, push.tint.b, 1.0); }
"""
CONSTANT = """float4 main() : SV_Target0 { return float4(%s, 0.0, 1.0); }
"""
COMPUTE = """RWTexture2D<float4> output : register(u2);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { output[id.xy] = -1.0; }
"""


def check_frame_times():
    """The GPU's clock against the CPU's: with a pause of 20 ms in each frame both see the same long ones, whatever else the GPU does"""
    tell("s")
    times = expect("frame times", "perf", frames=20, settle=3)
    tell("s")
    cpu, gpu = (times.get(clock, {}).get("median") or 0 for clock in ("cpu_frame_ms", "gpu_frame_ms"))
    check("the GPU's frame times", times.get("gpu_frame_ms", {}).get("frames", 0) >= 10 and cpu >= 20 and abs(gpu / cpu - 1) < 0.15, times)


def check_hitches():
    """The profiler: a frame of 300 ms that also creates a pipeline"""
    expect("recording", "profile", record=True)
    expect("the frames before the hitch", "wait_frames", frames=70)
    tell("h")
    reports, deadline = [], time.time() + Harness.LIMIT_SECONDS  # A job writes it, which other runs can keep waiting
    while not reports and time.time() < deadline:
        time.sleep(0.02)
        reports = [report for report in Harness.call("hitch_list", kind="hitch").get("reports", []) if report["frame_ms"] >= 300]
    status = expect("the profiler's state", "profile", record=False).get("hitches", {})
    check("the profiler's frames", status.get("frames", 0) >= 70 and status.get("hitches", 0) >= 1 and status.get("worst_ms", 0) >= 300 and 0 < status.get("median_ms", 0) < 150, status)
    if not check("the hitch is listed", len(reports) == 1, reports):
        return
    hitch = reports[0]
    check("the hitch's times", hitch["frame_ms"] < 1000 and 0 < hitch["median_ms"] < 150, hitch)
    check("the hitch's thread waits", any("Delay" in thread["top_wait"] or "Sleep" in thread["top_wait"] for thread in hitch["threads"] if thread["role"]), hitch)
    report = expect("the hitch", "hitch_get", id=hitch["id"], event_kind="pipeline").get("report", {})
    events = report.get("events", [])
    check("the hitch's pipeline", len(events) == 1 and "VulkanToolsTest.exe" in events[0]["caller"], events)


def check_settings():
    """Settings are changed, kept and read by the shaders (PresentPS is the replacement)"""
    def state(name):
        reply = expect(f"the settings with {name}", "get_settings")
        return next((setting for setting in reply.get("settings", []) if setting["key"] == name), {}), reply.get("compile_defines", {})

    setting, defines = state("Development.Setting01")
    check("the Vulkan build's defines", [defines.get(name) for name in ("_VULKAN", "_D3D11", "_D3D12")] == ["1", "0", "0"], defines)
    check("a setting's description", setting.get("type") == "float" and setting.get("value") == 0.25, setting)
    changed = expect("a setting", "set_setting", name="Development.Setting01", value="0.5")
    check("the setting's reply", changed.get("value") == 0.5 and changed.get("key") == "Development.Setting01", changed)
    expect("a frame recorded after it", "wait_frames", frames=2)
    read("the first window after it", [0.75, 0.5, 0.25], tolerance=0.003, view="swapchain")
    check("the setting's new value", state("Development.Setting01")[0].get("value") == 0.5)
    fails("a setting that isn't", "no setting", "set_setting", name="Development.Nothing", value="1")
    fails("a setting's bad value", "isn't a", "set_setting", name="Development.Setting01", value="many")
    expect("the setting back", "set_setting", name="Development.Setting01", value="0.25")


def inputs(value):
    """What InputsPS and InputsCS write: a cbuffer, a texture, a buffer and the push constants of the app's `value`"""
    return [value, value * 0.125, value * 100, value * 1000]


def check_frozen_inputs():
    """The app changes every input when it's told to: a call with frozen ones keeps writing what it did"""
    value = 1
    for shader, view in (("InputsPS", {}), ("InputsCS", {"view": "uav", "slot": 2})):
        args = {"hash": by_name[shader], **view}
        read(f"{shader} before", inputs(value), **args)
        state = expect(f"{shader} with frozen inputs", "debug_draw", instance=0, options="freeze_inputs=1", **args)
        check(f"{shader}'s inputs are frozen", state.get("shown") and not state.get("option_problem"), state)
        value += 1
        tell("i")
        expect("frames with the next inputs", "wait_frames", frames=4)
        read(f"{shader}, frozen", inputs(value - 1), instance=0, **args)
        read(f"{shader}'s next call, which isn't", inputs(value), instance=1, **args)
        shown(f"{shader}'s texture", [encoded(value * 0.125), 0, 0], hash=by_name[shader], instance=0, view="srv", slot=1, options="tonemap=0,auto_gamma=0,freeze_inputs=1")
        value += 1
        tell("i")
        expect("frames with the next inputs", "wait_frames", frames=4)
        read(f"{shader}'s frozen texture on screen", [encoded((value - 1) * 0.125), 0, 0], tolerance=0.003, view="swapchain")
        # Of every call
        state = expect(f"every {shader} with frozen inputs", "debug_draw", options="freeze_inputs=1", **args)
        check(f"every {shader}'s inputs are frozen", state.get("shown") and not state.get("option_problem"), state)
        value += 1
        tell("i")
        expect("frames with the next inputs", "wait_frames", frames=4)
        for instance in range(2):
            read(f"{shader} {instance}, all frozen", inputs(value - 1), instance=instance, **args)
        expect(f"{shader} without frozen inputs", "debug_draw", options="freeze_inputs=0")
        for instance in range(2):
            read(f"{shader} {instance}, live again", inputs(value), instance=instance, **args)
    for shader, problem, args in (("PushedPS", "the game pushes the descriptors of set 0", {}), ("LatePS", "set 0 can't be copied", {}),
                                  ("SecondaryFirstPS", "secondary command buffer's render pass, which can't be split", {}), ("QueryPS", "in a query, which can't be split", {}),
                                  ("ExtendedPS", "it uses extensions", {}), ("DepthCS", "a depth or multisampled image can't be copied on a queue without graphics", {"slot": 2})):
        state = expect(f"{shader} with inputs that can't be frozen", "debug_draw", hash=by_name[shader], options="freeze_inputs=1", **args)
        check(f"{shader}'s problem", problem in (state.get("option_problem") or ""), state)
    expect("the option back", "debug_draw", off=True, options="freeze_inputs=0")


def check_disabled_blends():
    """Additive draws after another one in their targets: alone without the blending"""
    for shader, blended, alone, args in (("SecondaryLastPS", [1.25, 0.5, 0.25, 1], [0.25, 0, 0, 0], {}), ("ObjectPS", [6, 0, 0, 2], [3, 0, 0, 1], {"instance": 1})):
        state = expect(f"{shader} without blending", "debug_draw", hash=by_name[shader], options="disable_blends=1", **args)
        check(f"{shader}'s blending is disabled", not state.get("option_problem"), state)
        read(f"{shader} without blending", alone, hash=by_name[shader], **args)
        expect(f"{shader} with blending", "debug_draw", options="disable_blends=0")
        read(f"{shader} with blending again", blended, hash=by_name[shader], **args)
    expect("the first of two draws without blending", "debug_draw", hash=by_name["ObjectPS"], instance=0, options="disable_blends=1")
    read("the second, which still blends", [6, 0, 0, 2], hash=by_name["ObjectPS"], instance=1)
    state = expect("a draw of a pipeline the GPU can pick", "debug_draw", hash=by_name["QueriedLastPS"], options="disable_blends=1")
    if PICKS:
        check("its problem", "the GPU picks it for device generated commands" in (state.get("option_problem") or ""), state)
    read("a query's last draw", [0.75, 0, 0, 1] if PICKS else [0.5, 0, 0, 0], hash=by_name["QueriedLastPS"])
    expect("the option back", "debug_draw", off=True, options="disable_blends=0")


def check_transfers():
    """The copies and the CPU's writes, by the numbers the app gave each"""
    expect("a capture of the transfers", "trace_capture")
    entries = expect("their list", "trace_list", limit=300, include_buffer_writes=True, include_cpu_reads=True).get("entries", [])
    by_call = {}
    for entry in entries:
        by_call.setdefault(entry.get("name"), []).append(entry)
    part, all_bytes = [256, 0, 0, 768, 1, 1], [0, 0, 0, 12288, 1, 1]
    for name, place, kind, field, wanted, target in (
            ("vkMapMemory", 0, "cpu_write", "cpu_access", {"dest_box": part}, {"type": "Buffer"}),
            ("vkFlushMappedMemoryRanges", 0, "cpu_write", "cpu_access", {"dest_box": [256, 0, 0, 512, 1, 1]}, {"type": "Buffer"}),
            ("vkInvalidateMappedMemoryRanges", 0, "cpu_read", "cpu_access", {"dest_box": [256, 0, 0, 512, 1, 1]}, {"type": "Buffer"}),
            ("vkUnmapMemory", 0, "cpu_write", "cpu_access", {"dest_box": part}, {"type": "Buffer"}),
            ("vkMapMemory", 1, "cpu_write", "cpu_access", {"dest_box": all_bytes}, {"type": "Memory", "debug_name": "2 buffers"}),
            ("vkUnmapMemory", 1, "cpu_write", "cpu_access", {"dest_box": all_bytes}, {"type": "Memory", "debug_name": "2 buffers"}),
            ("vkCmdUpdateBuffer", 0, "cpu_write", "cpu_access", {"api_function": "vkCmdUpdateBuffer", "dest_box": [0, 0, 0, 16, 1, 1]}, {"type": "Buffer"}),
            ("vkCmdCopyBuffer", 0, "copy", "copy", {"kind": "buffer_region", "source_box": [16, 0, 0, 80, 1, 1], "dest_offset": [32, 0, 0], "regions": 2}, {"type": "Buffer"}),
            ("vkCmdCopyBufferToImage", 0, "copy", "copy", {"kind": "region", "dest_subresource": 3, "dest_offset": [8, 16, 0], "buffer_offset": 128, "regions": None}, {}),
            ("vkCmdCopyImage", 0, "copy", "copy", {"kind": "region", "source_subresource": 3, "dest_subresource": 0, "source_box": [8, 16, 0, 12, 18, 1], "dest_offset": [1, 2, 0]}, {}),
            ("vkCmdBlitImage", 0, "copy", "copy", {"source_subresource": 0, "dest_subresource": 1, "source_box": [0, 0, 0, 32, 16, 1], "dest_box": [4, 0, 0, 12, 8, 1]}, {}),
            ("vkCmdResolveImage2", 0, "copy", "copy", {"kind": "resolve", "resolve_format": "R16G16B16A16_FLOAT"}, {})):
        found = by_call.get(name, [])
        if check(f"{name} {place} is listed", len(found) > place and found[place]["type"] == kind, found):
            details_of(f"{name} {place}", found[place]["index"], **{field: wanted}, target=target)
    listed = {entry.get("name") for entry in expect("the list without buffer writes", "trace_list", limit=300).get("entries", [])}
    check("it has no buffer writes", not listed & {"vkMapMemory", "vkFlushMappedMemoryRanges", "vkCmdUpdateBuffer"}, listed)


def check_purple():
    """The shader action: only with an output it can write, and one of the game's pipelines"""
    for shader, problem in (("BufferCS", "it writes no image of floats"), ("IntegerPS", "it writes no color of 32 bit floats"),
                            *([("PickedCS", "the GPU picks it for device generated commands")] if PICKS else [])):
        state = expect(f"{shader} in purple", "shader_state", hash=by_name[shader], action="purple")
        check(f"{shader}'s problem", state.get("action") == "purple" and problem in (state.get("action_error") or ""), state)
        state = expect(f"{shader} back", "shader_state", hash=by_name[shader], action="normal")
        check(f"{shader} is back", state.get("action") == "normal" and not state.get("action_error"), state)
    fails("a vertex shader in purple", "purple is for pixel and compute shaders", "shader_state", hash=by_name["FullscreenVS"], action="purple")
    fails("an action that isn't", "'action' is normal, skip or purple", "shader_state", hash=by_name["SubFirstPS"], action="green")
    for shader, purple, normal, args in (("SubFirstPS", [1, 0, 1, 1], [0.25, 0, 0, 1], {}), ("SecondaryCS", [1, 0, 1, 1], None, {"view": "uav", "slot": 2}),
                                         ("ObjectPS", [2, 0, 2, 2], [6, 0, 0, 2], {"instance": 1})):
        state = expect(f"{shader} in purple", "shader_state", hash=by_name[shader], action="purple")
        check(f"{shader} can", not state.get("action_error"), state)
        read(f"{shader} in purple", purple, hash=by_name[shader], **args)
        expect(f"{shader} back", "shader_state", hash=by_name[shader], action="normal")
        if normal:
            read(f"{shader} back", normal, hash=by_name[shader], **args)
        else:
            texel(f"{shader} back", [5, 7, 1, 1], hash=by_name[shader], **args)


def check_measuring():
    """The tools that count, time and wait"""
    check_frame_times()
    for name, args in (("draws", {"source": "draws", "hash": by_name["PresentPS"], "condition": "outside", "min": 3}),
                       ("constants", {"source": "cbuffer", "hash": by_name["SecondaryFirstPS"], "slot": 0, "condition": "outside", "max": 0.4}),
                       ("missing", {"source": "cbuffer", "hash": by_name["SecondaryFirstPS"], "slot": 9}),
                       ("setting", {"source": "value", "value": "Development.Setting01"})):
        expect(f"a watch of {name}", "watch", action="set", name=name, **args)
    expect("a watched setting", "set_dev_value", name="Development.Setting01", value="0.5")
    expect("some frames", "wait_frames", frames=6)
    watches = {watch["name"]: watch for watch in expect("the watches", "watch", action="read").get("watches", [])}
    check("the watched draws", watches.get("draws", {}).get("highest") == [2] and watches["draws"]["event_count"] >= 1, watches.get("draws"))
    values = watches.get("constants", {}).get("last", {}).get("values", "")
    check("the watched constants", values.startswith("0.5 0.25 0.125 0.5 |") and watches["constants"]["event_count"] >= 1, watches.get("constants"))
    check("a watched buffer that isn't there", watches.get("missing", {}).get("last_error") and not watches["missing"]["frames_sampled"], watches.get("missing"))
    check("the watched setting", watches.get("setting", {}).get("event_count", 0) >= 1, watches.get("setting"))
    check("the watches are cleared", expect("clearing the watches", "watch", action="clear").get("cleared") == 4)

    result = expect("a capture that waits for a shader", "trace_capture", trigger=by_name["ObjectPS"], max_frames=20)
    check("the shader it waited for", result.get("trigger_found") is not False, result)
    result = expect("a capture that waits for a shader that never draws", "trace_capture", trigger="0x00000001", max_frames=5)
    check("the shader it never found", result.get("trigger_found") is False and result.get("count") == 0, result)
    result = expect("draws per frame", "trace_capture", frames=3)
    check("the presents' draws per frame", by_name["PresentPS"].lower() in json.dumps(result).lower(), result)
    expect("one capture", "trace_capture", save_as="a")
    expect("another one", "trace_capture", save_as="b")
    result = expect("their difference", "trace_diff", a="a", b="b")
    check("two frames are the same", not result.get("blocks"), result)


def check_replacements(index):
    """The tools that work on replaced shaders, and what can't be replaced"""
    for shader, code in (("PresentPS", PRESENT), ("SubFirstPS", CONSTANT % "0.125, 0.5"), ("ObjectPS", CONSTANT % "9.0, 9.0"), ("GeneratedCS", COMPUTE), ("PickedCS", COMPUTE)):
        Harness.replace(f"{GPU}_{MODE}", by_name[shader], shader[-2:].lower(), code)
    expect("a dev setting", "set_dev_value", name="Development.Setting01", value="0.25")
    errors = str(expect("a reload", "reload_shaders").get("compilation_errors") or "")
    check("the replacements compile", not any(value.lower() in errors.lower() for value in hashes), errors)
    read("a replaced subpass", [0.125, 0.5, 0, 1], hash=by_name["SubFirstPS"])
    read("the subpass after it", [0.25, 1, 0, 2], hash=by_name["SubSecondPS"])
    read("the first window with Luma's cbuffers", [0.75, 0.25, 0.25], tolerance=0.003, view="swapchain")
    read("the first window's target", [0.75, 0.25, 0.25], tolerance=0.003, hash=by_name["PresentPS"], instance=0)
    read("the second window's target", [0.25, 0.25, 0.75], tolerance=0.003, hash=by_name["PresentPS"], instance=1)
    read("a replaced shader object", [18, 18, 0, 2], hash=by_name["ObjectPS"], instance=1)
    texel("a generated dispatch, which isn't replaced", [5, 7, 3, 1], hash=by_name["GeneratedCS"], view="uav", slot=2)
    if PICKS:
        texel("a dispatch the GPU picks, which isn't replaced", [5, 7, 5, 1], hash=by_name["PickedCS"], view="uav", slot=2)
    check_settings()
    log = read_log(RUN)
    for text in ("device generated commands run the game's shaders", *(["the GPU picks it for device generated commands"] if PICKS else [])):
        check(f"the log says '{text}'", log.count(text) == 1, log.count(text))
    counts = (expect("the replaced pipelines", "status").get("vulkan") or {}).get("variant_pipelines") or {}
    # PresentPS has a pipeline for each window
    check("the one the GPU picks failed, the others are replaced", counts.get("failed") == int(bool(PICKS)) and counts.get("ready") == 5 and counts.get("tracked", 0) > 4, counts)

    result = expect("an A/B of a setting", "ab", name="Development.Setting01", a=0.25, b=0.75, settle=2, repeats=2, view="swapchain", metrics=["flip"])
    check("the A/B's difference", abs(result.get("a_vs_b_mean_abs_diff", 0) - 0.5 / 4) < 0.01 and result.get("within_noise") is False and result.get("restored") == "0.25", result)
    result = expect("a sweep", "sweep", filter="Development.Setting01", include_core=True, settle=2)
    check("the sweep's verdict", result.get("changed", 0) >= 1 and result.get("fail") == 0 and not result.get("not_restored"), result)
    a = expect("an image", "read_resource", view="swapchain")
    if a:
        case = {"case": "test/present", "backend": "vulkan"}
        fails("a golden image that isn't there", "No baseline", "golden", path=a["path"], **case)
        expect("a golden image", "golden", path=a["path"], accept=True, **case)
        check("the golden image is the same", expect("the golden image's check", "golden", path=a["path"], **case).get("pass") is True)
    expect("a new capture", "trace_capture")
    entries = expect("its list", "trace_list", limit=200).get("entries", [])
    index = {hashes.get(entry.get("hash")): entry["index"] for entry in entries}
    result = expect("a replay case", "capture_pass", index=index["SubFirstPS"], case="test/subpass", overwrite=True)
    check("the replay case's files", result.get("rts", 0) >= 1 and os.path.exists(os.path.join(KEPT, "cases", "test", "subpass", "case.json")), result)
    fails("a replay case with Luma's set", "register spaces", "capture_pass", index=index["PresentPS"], case="test/refused")
    state = expect("a replaced shader's state", "shader_state", hash=by_name["SubFirstPS"], disasm=True)
    check("the replacement's disassembly", "OpEntryPoint" in str((state.get("custom_shader") or {}).get("disasm")), state)
    listed = expect("the replaced shaders", "shader_list", replaced_only=True).get("shaders", [])
    check("a replaced shader is listed", by_name["SubFirstPS"] in {shader["hash"] for shader in listed}, listed)
    expect("an unload", "reload_shaders", unload=True)
    read("the unloaded subpass", [0.25, 0, 0, 1], hash=by_name["SubFirstPS"])


def check_other_tools():
    """What answers without a feature of the backend"""
    path = expect("the stats", "dump_stats").get("path", "")
    expect("two frames for the stats", "wait_frames", frames=4)
    stats, deadline = {}, time.time() + Harness.LIMIT_SECONDS
    while not stats and time.time() < deadline:  # A job writes it
        with contextlib.suppress(OSError, json.JSONDecodeError), open(path, encoding="utf-8") as file:
            stats = json.load(file)
    check("the stats' file", os.path.basename(path) == "VulkanStats.json" and stats, path)
    average = {name: float(value) for name, value in stats.get("per_frame_average", {}).items()}
    wanted = {"dispatches": 7 + PICKS, "trace_rays": 1, "secondary_command_buffers": 2, "render_passes": 7}
    check("the stats' counts", all(name in average and abs(average[name] - value) < 0.3 for name, value in wanted.items()), average)
    check("the stats' device", "VK_EXT_shader_object" in stats.get("extensions", []) and stats.get("pipeline_layouts") == {"1 sets, 16 push constant bytes": 4}, stats)
    dumped = expect("a shader's dump", "dump_shader", hash=by_name["MsaaPS"]).get("file", "")
    with open(os.path.join(RUN, "MsaaPS.spv"), "rb") as wanted_file, open(dumped, "rb") as file:
        check("the dump is the game's SPIR-V", file.read() == wanted_file.read(), dumped)
    for shader, text in (("BufferCS", "RWBuffer<float4> texel_output : register(u6"), ("MsaaPS", "SV_SampleIndex"), ("ObjectCS", "#version 460")):
        reply = expect(f"{shader} decompiled", "dump_shader", hash=by_name[shader], decompile=True)
        code = open(reply["decompiled"], encoding="utf-8").read() if reply.get("decompiled") else ""
        check(f"{shader}'s source", text in code and "spirv-cross" in reply["decompiler"], (reply, code[:500]))
    # A text where older versions kept it is moved to where the reply says it is
    older = os.path.join(RUN, "Luma", "Cache", "Decomp", by_name["SecondaryCS"] + "_original.hlsl")
    os.makedirs(os.path.dirname(older), exist_ok=True)
    with open(older, "w", encoding="utf-8") as file:
        file.write("// kept before")
    reply = expect("a shader decompiled by an older version", "dump_shader", hash=by_name["SecondaryCS"], decompile=True)
    kept = reply.get("decompiled", "")
    check("its text is where the reply says", os.path.exists(kept) and open(kept, encoding="utf-8").read() == "// kept before", reply)
    again = expect("a shader decompiled again", "dump_shader", hash=by_name["MsaaPS"], decompile=True)
    check("the same file", os.path.basename(again.get("decompiled", "")) == by_name["MsaaPS"] + "_original.hlsl", again)
    for name, tool, args in (("super resolution's state", "sr_state", {}), ("frame generation's state", "fg_state", {}), ("the patches", "patch_state", {}),
                             ("a reload of the patches", "reload_patches", {})):
        expect(name, tool, **args)
    games = luma.call_tool("luma_list_games", {}).get("pids", [])
    check("the app is listed", Harness.game.pid in games, games)
    text = str(expect("the log", "log", lines=20, pattern="Vulkan:").get("lines"))
    check("the log's lines", "Vulkan:" in text, text[:300])
    names = {value["name"] for value in expect("the dev values", "dev_values").get("values", [])}
    check("the dev values' names", "Development.Setting01" in names, sorted(names)[:10])
    # DOOM's module has it on
    expect("super resolution off", "set_setting", name="Luma.SuperResolution.Provider", value="0")
    expect("a frame without it", "wait_frames", frames=2)
    fails("super resolution's inputs", "SR is not active", "sr_capture")
    expect("super resolution back", "set_setting", name="Luma.SuperResolution.Provider", value="1")
    fails("the motion vector patches", "motion vector module", "mv_patches")
    fails("a recipe that isn't", "no recipe", "set_recipe", identity="PS/none.recipe.yml", enabled=True)
    fails("a shader's action that isn't", "'action' is normal", "shader_state", hash=by_name["MsaaPS"], variant="original", action="none")
    kept = expect("the shader after it", "shader_state", hash=by_name["MsaaPS"])
    check("keeps its variant", kept.get("forced") == "auto", kept)
    fails("a hitch that isn't", "no such report", "hitch_get", id=12345)
    fails("Luma's UI texture", "'view' must be", "read_resource", view="ui")


def check_tools():
    names, entries = calls_of("a capture")
    check("the calls, in submission order", names == CLASSIC_CALLS + TOOLS_CALLS + LAST_CALLS, names)
    index = {name: entry["index"] for name, entry in zip(names, entries)}
    index["ObjectPS"] = next((entry["index"] for name, entry in zip(names, entries) if name == "ObjectPS"), None)
    if failures:
        return
    check_trace(index)
    check_readbacks(index)
    check_transfers()
    check_composition(entries)
    check_debug_draw(index)
    check_frozen_inputs()
    check_disabled_blends()
    check_measuring()
    check_hitches()
    check_replacements(index)
    check_purple()
    check_other_tools()


def check_layer():
    """Luma as a Vulkan layer below the system's loader, with the passes of the 1.0 app"""
    layers = os.path.join(RUN, "layer")
    os.makedirs(layers, exist_ok=True)
    shutil.copyfile(DLL, os.path.join(layers, "Luma.dll"))
    os.remove(DLL)  # Else the app would load it
    templates = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))), "Templates")
    shutil.copyfile(os.path.join(templates, "Luma_VulkanLayer.json"), os.path.join(layers, "Luma_VulkanLayer.json"))
    environment = dict(os.environ, VK_LAYER_PATH=layers + ";" + os.environ["VK_LAYER_PATH"], VK_INSTANCE_LAYERS="VK_LAYER_LUMA_overlay")
    Harness.set_output(RUN, "SDR", "[Development.Validation]\nDebugLayer = true\n")
    with running([EXE, GPU, "classic", "-", "validate", "exports"], cwd=RUN, env=environment):
        names, entries = calls_of("a capture")
        check("the calls, in submission order", names == CLASSIC_CALLS + LAST_CALLS, names)
        check_classic(depth_resolves="instance raised" in read_log(RUN))
        texel("an image the compute queue wrote", [0.25, 0, 0, 1], hash=by_name["DepthCS"], view="uav", slot=2)
        shown("a target", [encoded(0.5), 0, 0], hash=by_name["SubSecondPS"], options="tonemap=0,auto_gamma=0")
        expect("the debug draw off", "debug_draw", off=True)
        read("the first window", IMAGES[0], tolerance=0.003, view="swapchain")
        read("the second window", IMAGES[1], tolerance=0.003, view="swapchain", slot=1)
        read("the second window's target", IMAGES[1], tolerance=0.003, hash=by_name["PresentPS"], instance=1)
        Harness.replace(f"{GPU}_{MODE}", by_name["SubFirstPS"], "ps", CONSTANT % "0.125, 0.5")
        expect("a reload", "reload_shaders")
        read("a replaced subpass", [0.125, 0.5, 0, 1], hash=by_name["SubFirstPS"])
        check_frame_times()
    check("an instance destroyed with the loader's export", "its layers were loaded and are gone" in "".join(app_log), app_log[:5])
    log = read_log(RUN)
    # Its own answer is without the drivers' and the loader's extensions
    check("the instance's extensions are added", re.search(r"raised from 1\.0 to 1\.\d, [1-9]\d* extensions added", log), log[-3000:])
    for text in ("layer negotiated", "created (layer)", "which can't add the debug layer"):
        check(f"the log says '{text}'", text in log, log[-3000:])


def check_queues():
    """A present on the compute queue: Luma's work goes to the graphics queue, which another thread of the app uses too"""
    environment = dict(os.environ, VK_KHRONOS_VALIDATION_THREAD_SAFETY="true")
    modes = ("SDR", "HDR10") if is_hdr_on() else ("SDR",)
    if len(modes) == 1:
        skip(Harness.NO_HDR)
    for mode in modes:
        folder = make_run_folder(os.path.join(FOLDER, f"{GPU}-{MODE}-{mode}"), FILES, mode)
        exe, dll = (os.path.join(folder, os.path.basename(file)) for file in FILES)
        own = {shader: value for value, shader in own_shaders(FOLDER, folder, SHADERS).items()}
        Harness.set_output(folder, mode)
        with running([exe, GPU, "classic", dll, "validate", "queues"], cwd=folder, env=environment):
            for place in range(2):
                name = f"{mode}: the swapchain at {place} of the present"
                if mode == "SDR":
                    read(name, IMAGES[place], tolerance=0.003, view="swapchain", slot=place)
                else:
                    image = texels(name, view="swapchain", slot=place)
                    if image is not None:
                        found = image[0, 7, 5, :3]
                        if GPU == "amd" and "the surface can't present HDR10" in read_log(folder):  # To a window on another GPU's display: SDR instead
                            print("  HDR10: the surface can't present it, SDR instead")
                            check(name + "'s values", np.abs(found - np.array(IMAGES[place])[:3]).max() < 0.003, found)
                            continue
                        found = displayed(mode, found)
                        wanted = np.array(IMAGES[place]) ** 2.2 * 203 / 80
                        check(name + "'s values", np.abs(found - wanted).max() < 0.05, (found, wanted))
            if mode == "SDR":
                shown("a target", [encoded(0.5), 0, 0], hash=own["SubSecondPS"], options="tonemap=0,auto_gamma=0")
                shown("an image of the compute queue", [encoded(0.25), 0, 0], hash=own["DepthCS"], view="uav", slot=2)
                expect("the debug draw off", "debug_draw", off=True)
            texel(f"{mode}: an image the compute queue wrote", [0.25, 0, 0, 1], hash=own["DepthCS"], view="uav", slot=2)
            expect(f"{mode}: more frames", "wait_frames", frames=100)
        log = read_log(folder)
        wanted = 0 if mode == "SDR" or (GPU == "amd" and "the surface can't present HDR10" in log) else 1000104008  # VK_COLOR_SPACE_HDR10_ST2084_EXT
        color_spaces = [int(value) for value in re.findall(r"Vulkan: \S+ swapchain 0x\w+ created \(.*?, color space (\d+)", log)]
        check(f"{mode}: the swapchains' color space", color_spaces == [wanted, wanted], (color_spaces, wanted))
        check(f"{mode}: the log says where Luma draws", len(re.findall(r"the game presents on a queue without graphics \(family [1-9]\), Luma draws on its graphics queue \(family 0\)", log)) == 1, log[-3000:])
        check(f"{mode}: the overlay is drawn on the graphics queue", "overlay attached to swapchain" in log and not re.search(r"overlay attached to swapchain .* queue family [1-9]", log), log[-3000:])
        check(f"{mode}: nothing failed", not re.search(r"\] \[ERROR\]|couldn't go|vkQueueSubmit failed", log), log[-3000:])
    batches = [line for line in app_log if "batches of the other thread" in line]
    counts = [[int(number) for number in re.findall(r"(\d+) (?:batches|frames)", line)] for line in batches]
    check("the other thread submitted in every frame", len(counts) == len(modes) and all(submitted >= frames >= 100 for submitted, frames in counts), batches)
    print("\n".join(batches))


def check_debug():
    """Luma's validation settings: the app has no layer of its own, and does one thing wrong per frame.
    AMD's driver has one disk cache per exe path and mixes up devices with other extensions or features in it: each setting has its own copy of the app."""
    empty = os.path.join(RUN, "no layers")
    os.makedirs(empty, exist_ok=True)
    mistake = "VUID-vkCmdSetLineWidth-lineWidth-00788"
    for name, start, setting, environment in (("the debug layer", "debug-layer", "DebugLayer", os.environ), ("GPU validation", "gpu-validation", "GpuValidation", os.environ),
                                              ("a debug layer that isn't installed", "without-layer", "DebugLayer", dict(os.environ, VK_LAYER_PATH=empty, VULKAN_SDK=empty))):
        folder = make_run_folder(os.path.join(FOLDER, f"{GPU}-{MODE}-{start}"), FILES, setting)
        exe, dll = (os.path.join(folder, os.path.basename(file)) for file in FILES)
        own = {shader: value for value, shader in own_shaders(FOLDER, folder, SHADERS).items()}
        Harness.set_output(folder, "SDR", f"[Development.Validation]\n{setting} = true\n")
        with running([exe, GPU, "classic", dll, "mistake"], cwd=folder, env=environment):
            validation = expect(f"{name}: the status", "status").get("validation", {})
            if environment is not os.environ:
                reply = expect("a dump without the Vulkan SDK", "dump_shader", hash=own["MsaaPS"], decompile=True)
                check("its decompiler's error", "Install the Vulkan SDK" in reply.get("decompile_error", "") and "decompiled" not in reply and os.path.exists(reply.get("file", "")), reply)
        log = read_log(folder)
        if environment is not os.environ:
            check(f"{name}: the log says so", "the debug layer isn't installed" in log and mistake not in log and not validation.get("debug_layer"), (validation, log[-2000:]))
            continue
        check(f"{name}: is on", validation.get("debug_layer") is True and validation.get("gpu_validation") is (setting == "GpuValidation"), validation)
        check(f"{name}: the mistake's message", mistake in log and validation.get("errors", 0) >= 1, (validation, log[-2000:]))
        others = [line for line in log.splitlines() if "VUID-" in line and mistake not in line and "05137" not in line]
        check(f"{name}: no other error", not others, others[:5])


if MODE == "tools":
    Harness.set_output(RUN, "SDR")
    with running([EXE, GPU, "tools", DLL, "validate"], cwd=RUN):
        check_tools()
elif MODE == "layer":
    check_layer()
elif MODE == "queues":
    check_queues()
else:
    check_debug()
finish()
