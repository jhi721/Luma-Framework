"""Runs DxvkCaptureTest.exe with the module of VulkanDrawTest and checks that the draws of its resolution scaling window cover their whole target.

DXVK records on a thread of its own and presents on another, sets its viewports with their count, and links its pipelines from libraries.
Usage: DxvkScalingCheck.py <luma_mcp.py> <build folder> nvidia|amd scaling, with DXVK set to the folder of its release
"""
import os
import sys

from Harness import check, check_dxvk_log, expect, finish, get_dxvk_environment, list_calls, make_run_folder, running, set_output, skip, texels, wait_for_pipelines
from RunTools import lacks_changes

BRIDGE, BUILD, GPU, MODE = sys.argv[1:5]
MODULE, LUMA = (os.path.join(BUILD, "Luma2", *folder, "vulkan-1.dll") for folder in (("module-Development",), ()))
if lacks_changes(MODULE, LUMA):
    skip("all of it, there's no Development build of VulkanDrawTest with the changes of DOOM 2016's")
    finish()
FILES = [os.path.join(BUILD, "DxvkCaptureTest.exe"), MODULE, *(os.path.join(os.environ["DXVK"], "x64", name) for name in ("d3d11.dll", "dxgi.dll"))]
FOLDER = make_run_folder(os.path.join(BUILD, f"{GPU}-{MODE}"), FILES)
set_output(FOLDER, "SDR")
# DXVK turns them upside down
FULL, HALF, QUARTER = [0, 360, 640, -360, 0, 1], [0, 180, 320, -180, 0, 1], [0, 90, 160, -90, 0, 0.5]


with running([os.path.join(FOLDER, "DxvkCaptureTest.exe"), os.path.join(FOLDER, "vulkan-1.dll"), "scaling"], cwd=FOLDER, env=get_dxvk_environment(GPU, FOLDER, LUMA_TEST_SCALING="1")):
    # The window is opened on DXVK's thread while another one presents: no frame may be without it
    for frame in range(10):
        draws = [entry for entry in list_calls() if entry.get("stage") == "PS"]
        if not check("the draws", len(draws) >= 3, draws):
            break
        scaled, after, final = (expect("a draw's details", "trace_get", index=draw["index"]) for draw in draws[:3])
        good = check(f"frame {frame}: the draw in the window", scaled.get("viewports") == [FULL] and scaled.get("original_viewports") == [HALF], scaled.get("viewports"))
        good &= check(f"frame {frame}: the one after it", after.get("viewports") == [QUARTER] and not after.get("viewports_scaled"), after.get("viewports"))
        good &= check(f"frame {frame}: the one of all the target", final.get("viewports") == [FULL] and not final.get("viewports_scaled"), final.get("viewports"))
        if not good:
            break
    else:
        # All of the scene at half its values: its left half has the color, its right one twice that. The final draw has a shader of its own, which a
        # readback needs here: its count of a shader's calls starts at a present, which DXVK's recording of the next frame may be ahead of.
        wait_for_pipelines()
        draws = [entry for entry in list_calls() if entry.get("stage") == "PS"]
        image = texels("the final draw", index=draws[2]["index"])
        if image is not None:
            wanted = {(0, 0): 0.25, (100, 50): 0.5, (200, 100): 0.25, (300, 170): 0.25, (330, 10): 0.5, (639, 359): 0.5}
            found = {texel: float(image[0, texel[1], texel[0], 0]) for texel in wanted}
            check("the scene of both draws", all(abs(found[texel] - value) < 0.01 for texel, value in wanted.items()), found)
    scaling = (expect("status", "status").get("resources") or {}).get("scaling") or {}
    check("no other thread draws in the window", scaling.get("mode") == "Viewports Only" and scaling.get("viewport_rescales", 0) > 0 and scaling.get("cross_thread_overlaps") == 0, scaling)
check_dxvk_log(FOLDER)
finish()
