"""Runs VulkanCaptureTest.exe with Luma and checks what the dev MCP says about its frames, through the bridge's own code.

Usage: Check.py <luma_mcp.py> <build folder> nvidia|amd classic|modern
"""
import os
import sys
import time

from Harness import check, details_of, displayed, expect, fails, finish, is_hdr_on, list_calls, make_run_folder, own_shaders, read, running, skip, texels
import Harness

import numpy as np

BRIDGE, FOLDER, GPU, MODE = sys.argv[1:5]
RUN = make_run_folder(os.path.join(FOLDER, f"{GPU}-{MODE}"), [os.path.join(FOLDER, "VulkanCaptureTest.exe"), os.path.join(FOLDER, "Luma2", "vulkan-1.dll")])
# NVIDIA's driver has a profile for DOOM by its exe's name: vkGetDeviceProcAddr then returns the physical device's functions too
EXE = os.path.join(RUN, "DOOMx64vk.exe" if MODE == "classic" else "VulkanCaptureTest.exe")
if MODE == "classic":
    os.replace(os.path.join(RUN, "VulkanCaptureTest.exe"), EXE)
COMMAND = [EXE, GPU, MODE, os.path.join(RUN, "vulkan-1.dll"), "validate"]

hashes = own_shaders(FOLDER, RUN, ("FullscreenVS", "ScenePS", "AddPS", "FinalPS", "FillCS"))
by_name = {shader: value for value, shader in hashes.items()}

SCENE = """cbuffer Scene : register(b0) { float4 color; float4 scale; }
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return float4(%s, color.y, uv.x < 0.5 ? 0.25 : 4.0, 1.0); }
"""
UNBOUND = """Texture2D<float4> missing : register(t9);
float4 main(float4 position : SV_Position) : SV_Target0 { return missing.Load(int3(position.xy, 0)); }
"""
ADD = """struct Push { float4 tint; };
[[vk::push_constant]] Push push;
float4 main() : SV_Target0 { return push.tint * 2.0; }
"""
FILL = """RWTexture2D<float4> output : register(u0, space1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { output[id.xy] = float4(id.x, id.y, 2.0, 1.0); }
"""
MISPLACED = """float4 main([[vk::location(3)]] float2 uv : TEXCOORD0) : SV_Target0 { return uv.xyxy; }
"""
# Luma's cbuffers with what the game binds: Scene's set, push constants, a pushed or bound texture, the compute output
LUMA_SCENE = """#include "Includes/Common.hlsl"
cbuffer Scene : register(b0) { float4 color; float4 scale; }
float4 main() : SV_Target0 { return float4(LumaSettings.DevSetting01, color.y, LumaSettings.SwapchainSize.x / 640.0, 1.0); }
"""
LUMA_FINAL = """#include "Includes/Common.hlsl"
struct Push { float4 tint; };
[[vk::push_constant]] Push push;
Texture2D<float4> source : register(t1);
SamplerState source_sampler : register(s2);
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
   return float4(source.SampleLevel(source_sampler, uv, 0).g * push.tint.g, LumaSettings.DevSetting01, LumaData.RenderResolutionScale.x * 0.5, 1.0);
}
"""
LUMA_FILL = """#include "Includes/Common.hlsl"
RWTexture2D<float4> output : register(u0, space1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { output[id.xy] = float4(id.x, id.y, LumaSettings.DevSetting01, LumaData.RenderResolutionScale.y); }
"""
LUMA_UNBOUND = """cbuffer Missing : register(b3, space7) { float4 missing; }
float4 main() : SV_Target0 { return missing; }
"""


def replace(shader, code):
    Harness.replace(f"{GPU}_{MODE}", by_name[shader], shader[-2:].lower(), code)


def reload(name, **args):
    """Reloads and returns the build's errors about this run's shaders: the other runs' files are in the folder too"""
    errors = str(expect(name, "reload_shaders", **args).get("compilation_errors") or "")
    return [line for line in errors.splitlines() if any(value.lower() in line.lower() for value in hashes)]


def wait_for_variant(shader, wanted):
    """A forced variant is used once its pipelines are built, which is a job"""
    deadline = time.time() + Harness.LIMIT_SECONDS
    while time.time() < deadline:
        expect("a frame's capture", "trace_capture")
        entries = expect("its list", "trace_list", limit=100).get("entries", [])
        index = next((entry["index"] for entry in entries if entry.get("hash") == by_name[shader]), None)
        shaders = expect("its call", "trace_get", index=index).get("shaders", []) if index is not None else []
        if any(entry.get("hash") == by_name[shader] and entry.get("variant") == wanted for entry in shaders):
            return


def ran(name, shader, wanted):
    """Checks which variant of the shader a new capture says ran"""
    expect(name + "'s capture", "trace_capture")
    entries = expect(name + "'s trace list", "trace_list", limit=100).get("entries", [])
    entry = next((entry for entry in entries if entry.get("hash") == by_name[shader]), None)
    shaders = expect(name + "'s call", "trace_get", index=entry["index"]).get("shaders", []) if entry else []
    variant = next((entry.get("variant") for entry in shaders if entry.get("hash") == by_name[shader]), "not found")
    check(name + "'s variant", variant == wanted, (variant, shaders))


def fill_is(name, blue):
    output = texels(name, hash=by_name["FillCS"], view="uav", slot=0, space=1)
    if output is not None:
        check(name + "'s values", tuple(output[0, 7, 5]) == (5, 7, blue, 1), output[0, 7, 5])


def output_is(name, mode, output_mode, color_space, real_format, composed=True):
    """What the status says of the swapchain: the app's is 640x360, B8G8R8A8_UNORM and sRGB"""
    output = expect(name, "status").get("output") or {}
    wanted = {"mode": mode, "output_mode": output_mode, "color_space": color_space, "game_color_space": "sRGB (G22 P709)", "game_format": 87, "real_format": real_format, "game_width": 640, "game_height": 360,
              "real_width": 640, "real_height": 360, "composed": composed, "game_paper_white_nits": 80 if output_mode == "SDR" else 203, "display_mode": 0 if output_mode == "SDR" else 1}
    check(name + "'s output", {key: output.get(key) for key in wanted} == wanted and output.get("real_buffers", 0) >= 2 and output.get("game_buffers") == output["real_buffers"] and
          output.get("peak_nits", 0) > 0 and output.get("sdr_white_nits", 0) >= 80, output)


def count_pipelines(name, **wanted):
    counts = (expect(name, "status").get("vulkan") or {}).get("variant_pipelines") or {}
    check(name, {key: counts.get(key) for key in wanted} == wanted and counts.get("pending") == 0, counts)


Harness.set_output(RUN, "SDR")
with running(COMMAND, cwd=RUN):
    status = expect("status", "status")
    check("presenting", status.get("presenting"), status.get("presenting"))
    output_is("the status", "Mirror", "SDR", "sRGB (G22 P709)", 87)
    count_pipelines("no pipeline is replaced yet", ready=0, failed=0)
    expect("log", "log", lines=40)
    expect("settings", "get_settings")
    expect("dev values", "dev_values")

    listed = expect("shaders", "shader_list").get("shaders", [])
    check("every shader is listed", {shader["hash"] for shader in listed} >= set(hashes), (listed, hashes))

    entries = list_calls(include_vs=True)
    order = [hashes.get(entry.get("hash"), entry.get("name") or entry["type"]) for entry in entries]
    check("the calls, in submission order", order == ["FillCS", "ScenePS", "AddPS", "vkCmdClearColorImage", "FinalPS", "DisplayComposition", "Present"], order)
    index = {name: entry["index"] for name, entry in zip(order, entries)}

    def details(shader, **wanted):
        if check(f"{shader} was captured", shader in index, order):
            details_of(shader, index[shader], **wanted)

    modern = MODE == "modern"
    details("ScenePS", draw={"vertex_count": 3, "topology": 4}, rasterizer={"cull": "BACK" if modern else "NONE", "front_ccw": not modern},
            depth_stencil={"depth_enable": True, "depth_write": True, "depth_func": "LESS_EQUAL"}, rtvs={"slot": 0, "format": "R11G11B10_FLOAT", "size": [640, 360, 1, 1]},
            cbs={"slot": 0, "stage": "PS", "heap_type": "Mapped"})
    details("AddPS", rtvs={"blend": "ONE ADD ONE / alpha ONE ADD ZERO"}, cbs={"slot": 0, "space": 1000, "resource": "push constants"})
    details("FinalPS", rtvs={"format": "R16G16B16A16_FLOAT", "in_place_from": "B8G8R8A8_UNORM"}, srvs={"slot": 1, "format": "R11G11B10_FLOAT"}, samplers={"slot": 2})
    details("FillCS", draw={"dispatch": [8, 8, 1]}, uavs={"slot": 0, "space": 1, "format": "R16G16B16A16_FLOAT"})

    scene, add, final, fill = (by_name[name] for name in ("ScenePS", "AddPS", "FinalPS", "FillCS"))
    read("the scene draw's left half", [0.5, 0.25, 0.125], hash=scene, x=0)
    read("the scene draw's right half", [1, 0.5, 0.25], hash=scene, x=639)
    read("the added draw's left half", [0.75, 0.25, 0.125], hash=add, x=0)
    read("the depth", [0.25], hash=scene, view="depth")
    fill_is("the compute output", 0.5)
    read("the swapchain", [0.375, 0.125, 0.0625], tolerance=0.003, view="swapchain", x=0)
    constants = expect("the scene constants", "read_cbuffer", hash=scene, slot=0, space=0)
    check("the scene constants' values", constants.get("rows", [""])[0].startswith("c0: 1 0.5 0.25 1 |") and constants["rows"][1].startswith("c1: 0.5 "), constants)
    constants = expect("the push constants", "read_cbuffer", hash=add, slot=0, space=1000)
    check("the push constants' values", constants.get("rows", [""])[0].startswith("c0: 0.25 0 0 0 |"), constants)
    reads = expect("a pass", "read_pass", hash=scene, reads=["rtv:0", "depth", "cb:0"])
    check("the pass's reads", len(reads.get("reads", [])) == 3 and "error" not in str(reads), reads)
    fails("a view that isn't bound", "has no srv", "read_resource", hash=scene, view="srv", slot=9)
    fails("a constant buffer that isn't bound", "no constant buffer", "read_cbuffer", hash=scene, slot=7)
    read("the draw of a secondary command buffer", [0.375, 0.125, 0.0625], tolerance=0.003, hash=final, x=0)
    expect("a shader's dump", "dump_shader", hash=scene)

    # The app destroyed its shader modules long ago
    vanilla = [0.5, 0.25, 0.125]
    replace("ScenePS", SCENE % "2.0")
    replace("AddPS", ADD)
    replace("FillCS", FILL)
    check("the replacements compile", not (errors := reload("a reload")), errors)
    read("the replaced scene draw's left half", [2, 0.5, 0.25], hash=scene, x=0)
    read("the replaced scene draw's right half", [2, 0.5, 4], hash=scene, x=639)
    read("the replaced draw with push constants", [2.5, 0.5, 0.25], hash=add, x=0)
    fill_is("the replaced compute output", 2)
    ran("the replaced draw", "ScenePS", "file")
    ran("the replaced dispatch", "FillCS", "file")
    count_pipelines("the replaced pipelines", ready=3, failed=0)

    expect("forcing the original", "shader_state", hash=scene, variant="original")
    wait_for_variant("ScenePS", "original")
    read("the forced original", vanilla, hash=scene, x=0)
    ran("the forced original", "ScenePS", "original")
    expect("forcing nothing", "shader_state", hash=scene, variant="auto")

    replace("ScenePS", SCENE % "4.0")
    check("the edit compiles", not (errors := reload("a reload after an edit")), errors)
    read("the edited scene draw", [4, 0.5, 0.25], hash=scene, x=0)

    replace("ScenePS", SCENE % "nonsense")
    reload("a reload with a compilation error")
    state = expect("the broken shader's state", "shader_state", hash=scene).get("custom_shader") or {}
    check("the compilation error is reported", state.get("compilation_failed") and "nonsense" in str(state.get("compilation_errors")), state)
    read("the last one that compiled", [4, 0.5, 0.25], hash=scene, x=0)

    replace("ScenePS", UNBOUND)
    reload("a reload with a binding the game's shader hasn't")
    read("the game's shader instead of the rejected one", vanilla, hash=scene, x=0)

    replace("ScenePS", MISPLACED)
    reload("a reload with an input the game's shader hasn't")
    read("the game's shader instead of the one with another input", vanilla, hash=scene, x=0)

    replace("ScenePS", SCENE % "8.0")
    reload("a reload after the fix")
    read("the fixed scene draw", [8, 0.5, 0.25], hash=scene, x=0)
    expect("an unload", "reload_shaders", unload=True)
    read("the unloaded scene draw", vanilla, hash=scene, x=0)
    fill_is("the unloaded compute output", 0.5)
    reload("a load again")
    read("the scene draw loaded again", [8, 0.5, 0.25], hash=scene, x=0)

    # Luma's own descriptor set, next to the game's
    expect("a dev setting", "set_setting", name="Development.Setting01", value="0.25")
    replace("ScenePS", LUMA_SCENE)
    replace("FinalPS", LUMA_FINAL)
    replace("FillCS", LUMA_FILL)
    check("the replacements that read Luma's cbuffers compile", not (errors := reload("a reload with Luma's cbuffers")), errors)
    read("the scene draw with Luma's cbuffers", [0.25, 0.5, 1], hash=scene, x=0)
    read("the draw after it, which reads none", [0.75, 0.5, 1], hash=add, x=0)
    read("the final draw with Luma's cbuffers", [0.25, 0.25, 0.5], tolerance=0.003, view="swapchain", x=0)
    fill_is("the compute output with Luma's cbuffers", 0.25)
    expect("another dev setting", "set_setting", name="Development.Setting01", value="0.75")
    read("the scene draw after the setting changed", [0.75, 0.5, 1], hash=scene, x=0)
    read("the final draw after the setting changed", [0.25, 0.75, 0.5], tolerance=0.003, view="swapchain", x=0)
    fill_is("the compute output after the setting changed", 0.75)
    expect("a capture with Luma's cbuffers", "trace_capture")
    entries = expect("its list", "trace_list", limit=100).get("entries", [])
    for shader, slots in (("ScenePS", {13}), ("FinalPS", {12, 13}), ("FillCS", {12, 13})):
        entry = next((entry for entry in entries if entry.get("hash") == by_name[shader]), {"index": 0})
        buffers = [buffer for buffer in expect(f"{shader}'s call", "trace_get", index=entry["index"]).get("cbs", []) if buffer.get("space") == 7]
        check(f"{shader}'s Luma cbuffers in the trace", {buffer["slot"] for buffer in buffers} == slots and all(buffer.get("fields") for buffer in buffers), buffers)
    constants = expect("LumaSettings", "read_cbuffer", hash=scene, slot=13, space=7)
    check("LumaSettings' values", constants.get("rows", [""])[0].startswith("c0: 640 360 "), constants)
    replace("ScenePS", LUMA_UNBOUND)
    reload("a reload with a cbuffer Luma's set hasn't")
    read("the game's shader instead of the one with an unknown Luma cbuffer", vanilla, hash=scene, x=0)
    count_pipelines("without the rejected one", ready=3, failed=0)
    replace("ScenePS", LUMA_SCENE)
    reload("a reload with Luma's cbuffers again")
    count_pipelines("all of them", ready=4, failed=0)

# Another start, with the files there from the first pipeline on
with running(COMMAND, cwd=RUN):
    read("the replaced scene draw after a start", [0.75, 0.5, 1], hash=scene, x=0)
    fill_is("the replaced compute output after a start", 0.75)


# HDR output: the game's gamma 2.2 image at the paper white. Only on a display that has HDR on: Luma would turn it on.
for path in Harness.written:
    with open(path, "w", newline="\n") as file:
        file.write("float4 main() : SV_Target0 { broken }\n")
for mode, color_space, color_space_name, real_format in (("HDR10", 1000104008, "HDR10 (G2084 P2020)", 24), ("scRGB", 1000104002, "scRGB (G10 P709)", 10)):
    if not is_hdr_on():
        skip(Harness.NO_HDR)
        break
    Harness.set_output(RUN, mode)
    with running(COMMAND, cwd=RUN):
        found = texels(f"the {mode} swapchain", view="swapchain")
        log = str(expect("the log", "log", lines=400))
        # AMD's driver offers no HDR to a window on another GPU's display
        fallback = GPU == "amd" and f"the surface can't present {mode}" in log
        texel = np.zeros(3) if found is None else found[0, 100, 0, :3].astype(np.float64)
        image = np.array([0.375, 0.125, 0.0625])
        if fallback:
            print(f"  {mode}: the surface can't present it, SDR instead")
            check(f"the SDR image in {mode}'s place", np.abs(texel - image).max() < 0.01, texel)
        else:
            wanted = image**2.2 * 203 / 80
            check(f"the {mode} swapchain's values", np.abs(displayed(mode, texel) - wanted).max() < 0.02, (texel, displayed(mode, texel), wanted))
            check(f"presents {mode}", f"color space {color_space}" in log, log[-1500:])
            output_is(f"the {mode} status", "Mirror", mode, color_space_name, real_format)
# The game presents by itself
Harness.set_output(RUN, "SDR", '[Luma.Swapchain]\nMode = "Native"\n')
with running(COMMAND, cwd=RUN):
    read("the game's own swapchain", [0.375, 0.125, 0.0625], tolerance=0.003, view="swapchain", x=0)
    output_is("the game's own swapchain", "Native", "SDR", "sRGB (G22 P709)", 87, composed=False)
finish()
