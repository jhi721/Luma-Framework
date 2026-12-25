"""Runs DxvkCaptureTest.exe with the module of VulkanDrawTest and checks what the dev MCP says about the frames DXVK makes of it, with each way it has to bind descriptors.

Usage: DxvkCheck.py <luma_mcp.py> <build folder> nvidia|amd heap|buffer|sets, with DXVK set to the folder of its release
"""
import contextlib
import os
import sys
import time

from Harness import check, check_dxvk_log, details_of, encoded, expect, fails, finish, get_binding_model, get_dxvk_environment, list_calls, make_run_folder, read, read_log, replace, running, set_output, shown, skip, texels, wait_for_pipelines, wait_for_shaders
from RunTools import copy_resources, lacks_changes
import Harness

BRIDGE, BUILD, GPU, MODE = sys.argv[1:5]
OPTIONS = {
    "heap": "dxvk.enableDescriptorHeap=True",
    "buffer": "dxvk.enableDescriptorHeap=False;dxvk.enableDescriptorBuffer=True",
    "sets": "dxvk.enableDescriptorHeap=False;dxvk.enableDescriptorBuffer=False",
}
# DOOM 2016's module has draw callbacks, with which DXVK only gets sets
MODULE, LUMA = (os.path.join(BUILD, "Luma2", *folder, "vulkan-1.dll") for folder in (("module-Development",), ()))
if lacks_changes(MODULE, LUMA):
    skip("all of it, there's no Development build of VulkanDrawTest with the changes of DOOM 2016's")
    finish()
UPGRADE_FORMATS = "R11G11B10_FLOAT"
FILES = [os.path.join(BUILD, "DxvkCaptureTest.exe"), MODULE, *(os.path.join(os.environ["DXVK"], "x64", name) for name in ("d3d11.dll", "dxgi.dll"))]
FOLDER = make_run_folder(os.path.join(BUILD, f"{GPU}-{MODE}"), FILES, OPTIONS[MODE] + UPGRADE_FORMATS)

copy_resources("Shaders", FOLDER)
Harness.REPLACEMENTS = os.path.join(FOLDER, "Luma", "Shaders")

LUMA_FILL = """#include "Includes/Core/Common.hlsl"
RWTexture2D<float4> output : register(u%d, space%d);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { output[id.xy] = float4(id.y, id.x, LumaSettings.DevSetting01, LumaData.RenderResolutionScale.y); }
"""

LUMA_SCENE = """#include "Includes/Core/Common.hlsl"
cbuffer Scene : register(b%d, space%d) { float4 color; float4 scale; }
float4 main() : SV_Target0 { return float4(LumaSettings.DevSetting01, color.y, LumaSettings.SwapchainSize.x / 640.0, 1.0); }
"""


def wait_for_live(condition):
    """What the status says of the images that follow the settings, at the latest after a few seconds"""
    deadline = time.time() + 10
    while True:
        live = ((expect("status", "status").get("resources") or {}).get("vulkan") or {}).get("live") or {}
        if condition(live) or time.time() > deadline:
            return live
        time.sleep(0.05)


# The scene's target, drawn to and sampled through every kind of descriptor
set_output(FOLDER, "SDR", f'[Luma.Resources]\nChains = 2\n[Development.Resources]\nUpgradeFormats = "{UPGRADE_FORMATS}"\n')
# What the chains learned in the last run: the final draw's target would be upgraded too
with contextlib.suppress(FileNotFoundError):
    os.remove(os.path.join(FOLDER, "Luma", "Cache", "Vulkan", "ShaderOutputs.bin"))

with running([os.path.join(FOLDER, "DxvkCaptureTest.exe"), os.path.join(FOLDER, "vulkan-1.dll")], cwd=FOLDER, env=get_dxvk_environment(GPU, FOLDER, DXVK_CONFIG=OPTIONS[MODE], LUMA_TEST_READBACK="off", LUMA_TEST_UNPATCHED="1")):
    status = expect("status", "status")
    check("presenting", status.get("presenting"), status)
    wait_for_shaders(FOLDER)
    check("Luma presents the frames", "the game presents by itself" not in read_log(FOLDER))
    wait_for_pipelines()
    # The final draw reads the scene's target, through a descriptor of this mode
    check("a chain finds the final draw's target", "reads an upgraded image for a 640x360 image of VkFormat" in read_log(FOLDER))
    entries = list_calls(include_vs=True)
    calls = [entry.get("name") or entry.get("stage") or entry["type"] for entry in entries]
    if check("the calls, in submission order", calls == ["CS", "PS", "PS", "PS", "DisplayComposition", "Present"], calls):
        fill, scene, final, present = entries[:4]
        uav = details_of("the compute call", fill["index"], uavs={"format": "R16G16B16A16_FLOAT", "size": [64, 64, 1, 1]}).get("uavs", [{}])[0]
        constants = details_of("the scene draw", scene["index"], rtvs={"format": "R16G16B16A16_FLOAT", "in_place_from": "R11G11B10_FLOAT"}, depth_stencil={"depth_enable": True, "depth_func": "LESS"},
                               cbs={"heap_type": "Mapped"}).get("cbs", [{}])[0]
        values = [field["value"] for field in constants.get("fields", [])]
        check("the scene draw's constants", values == ["1, 0.5, 0.25, 1", "0.5, 0.5, 0, 0"], constants)
        srv = details_of("the final draw", final["index"], rtvs={"format": "B8G8R8A8_UNORM"}, srvs={"format": "R16G16B16A16_FLOAT", "in_place_from": "R11G11B10_FLOAT"},
                         samplers={"filter": "MIN_LINEAR_MAG_LINEAR_MIP_LINEAR"}).get("srvs", [{}])[0]
        details_of("DXVK's present draw", present["index"], srvs={"slot": 0, "format": "B8G8R8A8_UNORM"})

        # The bindings, which DXVK numbers
        sampled = {"view": "srv", "slot": srv.get("slot"), "space": srv.get("space", 0)}
        written = {"view": "uav", "slot": uav.get("slot"), "space": uav.get("space", 0)}
        read("the scene draw's left half", [0.5, 0.25, 0.125], hash=scene["hash"], x=0)
        read("the scene draw's right half", [1, 0.5, 0.25], hash=scene["hash"], x=639)
        read("the final draw's left half", [0.25, 0.125, 0.0625], tolerance=0.003, hash=final["hash"], x=0)
        read("the image the final draw samples", [0.5, 0.25, 0.125], hash=final["hash"], **sampled, x=0)
        output = texels("the compute output", hash=fill["hash"], **written)
        if output is not None:
            check("the compute output's values", tuple(output[0, 7, 5]) == (5, 7, 0.5, 1), output[0, 7, 5])
        result = expect("the scene constants", "read_cbuffer", hash=scene["hash"], slot=constants.get("slot"), space=constants.get("space", 0))
        check("the scene constants' values", result.get("rows", [""])[0].startswith("c0: 1 0.5 0.25 1 |"), result)
        # The views come from descriptors in memory, but for the targets
        plain = "tonemap=0,auto_gamma=0,linear_to_gamma=0,gamma_to_linear=0"
        shown("the scene's target", [encoded(value) for value in (0.5, 0.25, 0.125)], x=0, index=scene["index"], options=plain)
        shown("the image the final draw samples, on the right", [encoded(value) for value in (1, 0.5, 0.25)], x=639, index=final["index"], **sampled)
        state = expect("the compute output", "debug_draw", index=fill["index"], **written)
        check("the compute output is shown", state.get("shown") and not state.get("problem") and state.get("size", [])[:2] == [64, 64], state)
        output = texels("the compute output on screen", view="swapchain")
        if output is not None:
            texel = output[0, 180, 320, :3]
            check("the compute output's colors on screen", abs(texel - (1, 1, encoded(0.5))).max() <= 0.003, texel)
        # The call's thread records and submits frames while the target changes
        targets = (({"index": final["index"], **sampled}, [640, 360]), ({"index": fill["index"], **written}, [64, 64]))
        wrong = []
        for change in range(24):
            target, size = targets[change % 2]
            state = expect(f"the change {change + 1} of the target", "debug_draw", **target)
            if not state.get("shown") or state.get("problem") or state.get("size", [])[:2] != size:
                wrong.append((change, state))
        check("a new target never shows the last one's image", not wrong, wrong[:2])
        # What changes the call itself: its descriptors can only be exchanged when they are in sets
        state = expect("the final draw with frozen inputs", "debug_draw", index=final["index"], options="freeze_inputs=1,disable_blends=1")
        if MODE == "sets":
            check("its inputs are frozen", state.get("shown") and not state.get("option_problem"), state)
        else:
            check("they can't be frozen, and it's shown", state.get("shown") and "descriptors in memory" in (state.get("option_problem") or ""), state)
        read("the final draw meanwhile", [0.25, 0.125, 0.0625], tolerance=0.003, hash=final["hash"], x=0)
        expect("the debug draw off", "debug_draw", off=True, options="disable_blends=0")
        for call, wanted, args in ((scene, [1, 0, 1], {}), (fill, [1, 0, 1, 1], written)):
            state = expect("a shader in purple", "shader_state", hash=call["hash"], action="purple")
            check("it can be", state.get("action") == "purple" and not state.get("action_error"), state)
            read(f"the {call.get('stage')} in purple", wanted, hash=call["hash"], **args)
            expect("the shader back", "shader_state", hash=call["hash"], action="normal")
        read("the scene draw after it", [0.5, 0.25, 0.125], hash=scene["hash"], x=0)
        # Replacements that read Luma's cbuffers and the game's own bindings, in each way DXVK binds them
        expect("a dev setting", "set_setting", name="Development.Setting01", value="0.25")
        replace(f"{GPU}_{MODE}", fill["hash"], "cs", LUMA_FILL % (uav.get("slot"), uav.get("space", 0)))
        replace(f"{GPU}_{MODE}", scene["hash"], "ps", LUMA_SCENE % (constants.get("slot"), constants.get("space", 0)))
        expect("a reload", "reload_shaders")
        for setting in (0.25, 0.75):
            expect(f"the dev setting at {setting}", "set_setting", name="Development.Setting01", value=str(setting))
            output = texels(f"the replaced compute output at {setting}", hash=fill["hash"], **written)
            if output is not None:
                check("the replaced compute output's values", tuple(output[0, 7, 5]) == (7, 5, setting, 1), output[0, 7, 5])
            read(f"the replaced scene draw at {setting}", [setting, 0.5, 1], hash=scene["hash"])
            read(f"the final draw after it at {setting}", [setting / 2, 0.25, 0.5], tolerance=0.003, hash=final["hash"])
        buffer = expect("LumaSettings", "read_cbuffer", hash=scene["hash"], slot=13, space=7)
        check("LumaSettings' values", buffer.get("rows", [""])[0].startswith("c0: 640 360 "), buffer)
        # DXVK links its pipelines from libraries: only their create infos have the shaders
        replace(f"{GPU}_{MODE}", final["hash"], "ps", "float4 main() : SV_Target0 { return float4(0.75, 0.5, 0.125, 1.0); }\n")
        expect("a reload of the final draw's shader", "reload_shaders")
        read("the replaced final draw", [0.75, 0.5, 0.125], tolerance=0.003, hash=final["hash"], x=0)
        expect("an unload", "reload_shaders", unload=True)
        read("the unloaded scene draw", [0.5, 0.25, 0.125], hash=scene["hash"], x=0)
        fails("a view that isn't bound", "has no srv", "read_resource", hash=scene["hash"], view="srv", slot=9)
        # The upgrades off and on again while DXVK records on its thread. With descriptors in memory the scene's target can't follow.
        for on in (False, True):
            expect(f"the upgrades {on}", "set_setting", name="Luma.Resources.Upgrades", value=on)
            live = wait_for_live(lambda live: live.get("behind") == 0 and live.get("switched") == (1 if not on else 0) if MODE == "sets" else live.get("behind") == 0 if on else "descriptors to memory" in str(live.get("images")))
            if MODE == "sets":
                check(f"the images follow the upgrades {on}", live.get("behind") == 0 and live.get("switches") == (2 if on else 1), live)
            else:
                check(f"the images keep their format, {on}", live.get("switches") == 0 and (on or "descriptors to memory" in live["images"][0]["reason"]), live)
            now = {"format": "R11G11B10_FLOAT"} if MODE == "sets" and not on else {"format": "R16G16B16A16_FLOAT"}
            entries = [entry for entry in list_calls() if entry.get("hash") in (scene["hash"], final["hash"])]
            details_of(f"the scene draw, upgrades {on}", entries[0]["index"], rtvs=now)
            details_of(f"the final draw, upgrades {on}", entries[1]["index"], srvs=now)
            read(f"the scene draw, upgrades {on}", [0.5, 0.25, 0.125], hash=scene["hash"], x=0)
            read(f"the final draw, upgrades {on}", [0.25, 0.125, 0.0625], tolerance=0.003, hash=final["hash"], x=0)
model = get_binding_model(check_dxvk_log(FOLDER))
check("DXVK binds descriptors as asked", model == {"heap": "Descriptor heap", "buffer": "Descriptor buffer", "sets": "Legacy"}[MODE], model)
finish()
