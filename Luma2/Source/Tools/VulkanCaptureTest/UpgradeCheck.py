"""Runs UpgradeTest.exe with Luma, which checks its images itself, and checks what Luma's log and dev MCP say about them.

Usage: UpgradeCheck.py <luma_mcp.py> <build folder> nvidia|amd upgrades
"""
import contextlib
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import zlib

from Harness import check, displayed, expect, failures, finish, is_hdr_on, luma, make_run_folder, own_shaders, read_log, replace, skip, texels, write_dump
from RunTools import copy_resources, lacks_changes
import Harness

import numpy as np

BRIDGE, FOLDER, GPU, _ = sys.argv[1:5]
PUBLISHING = os.path.join(FOLDER, "Luma2", "publishing", "vulkan-1.dll")
# VulkanDrawTest's: has the seeds in its options, which Publishing has no settings for, and the resolution scaling
MODULE, MODULE_PUBLISHING = (os.path.join(FOLDER, "Luma2", f"module-{name}", "vulkan-1.dll") for name in ("Development", "Publishing"))
UPGRADE_FORMATS = "R8G8B8A8_UNORM, R8G8B8A8_UNORM_SRGB, R8_SNORM, R8G8_SNORM, R16_SNORM, R16G16_SNORM, R32G32_FLOAT, D16_UNORM, D24_UNORM_S8_UINT, NONSENSE"
# What the log says once for each image that isn't upgraded, or copy that isn't converted
SKIPPED = ["depth formats can't be converted", "a copy to a buffer with an upgraded image was skipped", "a blit with an upgraded image was skipped",
           "a copy of an image with an upgraded image was skipped, multisampled images can't be converted", "a secondary command buffer was recorded without its images",
           "goes on running a secondary command buffer without recording it again", "image keeps VkFormat 103, shaders write to it as a storage image, and Luma doesn't take its format out of them",
           "its result is lost: Luma doesn't know one of the images", "the driver refused a render pass for upgraded images", "nor could one that draws nothing: the game is told there's no memory left"]
SHADERS = ("FillVS", "TopVS", "ColorPS", "TwoPS", "SamplePS", "StorePS", "ReadCS", "AddCS", "CopyCS", "R8CS", "RG8CS", "R16CS", "RG16CS")
COMPUTE = "its queue isn't a graphics one"
REASONS = {
    "classic": ["it's sparse", "its memory is also another image's", "reads an upgraded image of VkFormat 37 as the game doesn't expect"],
    "modern": ["its memory is also another image's", "it can have both sRGB views and others", "it can have integer views", "it has an extension Luma can't upgrade it with (VkStructureType 1000072001)",
               "the swapchain's images keep VkFormat 44", "pipelines for upgraded images are made without what Luma doesn't know",
               "the driver refused a framebuffer for upgraded images"],
}


# The other card's run goes beside this one and reads the same replacements
RUN = zlib.crc32(f"{GPU}-upgrades".encode())
OWN = os.path.join(FOLDER, f"{GPU}-upgrades")
os.makedirs(OWN, exist_ok=True)
HASHES = {name: value for value, name in own_shaders(FOLDER, OWN, SHADERS, RUN).items()}
HDR = is_hdr_on()
if not HDR:
    skip(Harness.NO_HDR)


class App:
    """An app of its own for each mode"""

    def __init__(self, mode, upgraded, dll, output="scRGB", seeds="", chains="", scaling="", start=""):
        output = output if HDR else "SDR"
        self.mode, self.upgraded, self.display, self.seeds, self.chains, self.scaling, self.start, self.output, self.ready = mode, upgraded, output, seeds, chains, scaling, start, [], threading.Event()
        # "dropped" goes on with the others' outputs in a folder of its own: it runs beside them
        self.name = "chains-dropped" if chains == "dropped" else "chains" if chains else "seeds" if seeds else scaling or upgraded
        self.publishing = dll in (PUBLISHING, MODULE_PUBLISHING)
        if dll == MODULE_PUBLISHING:
            self.name += "-publishing"
        if start == "split":
            self.name += "-split"
        self.traced = chains and dll == MODULE  # The app looks at the trace itself
        if self.traced:
            self.name += "-traced"
        self.folder = make_run_folder(os.path.join(FOLDER, f"{GPU}-upgrades", f"{mode}-{self.name}"), [os.path.join(FOLDER, "UpgradeTest.exe"), dll], UPGRADE_FORMATS)
        own_shaders(FOLDER, self.folder, SHADERS, RUN)
        if scaling:  # The shaders of Luma's passes, and Publishing's compiler, as in a released mod
            for resources in ("Shaders", "Textures"):
                copy_resources(resources, self.folder)
            os.makedirs(os.path.join(self.folder, "Luma", "Bin", "DXC-SPIRV"), exist_ok=True)
            shutil.copyfile(os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxcompiler.dll"), os.path.join(self.folder, "Luma", "Bin", "DXC-SPIRV", "dxcompiler.dll"))
        chained = f"Chains = {1 if chains == 'direct' else 2}\n" if chains else ""
        # The module has the others' rules
        rules = "" if scaling in ("dimensions", "resources", "live") else f'UpgradeShaders = "{CHAIN_SEEDS[chains] if chains else SEEDS}"' if chains or seeds else f'UpgradeFormats = "{UPGRADE_FORMATS}"'
        Harness.set_output(self.folder, output, f'[Luma.Resources]\nUpgrades = {"false" if upgraded == "off" else "true"}\n{chained}[Development.Resources]\n{rules}\n')
        if chains == "dropped":
            os.makedirs(os.path.dirname(self.get_outputs()), exist_ok=True)
            shutil.copyfile(outputs_of_chains, self.get_outputs())
        if "first" in (seeds, chains, start) or scaling in ("dimensions", "live"):
            for file in (self.get_outputs(), self.get_scaled()):
                with contextlib.suppress(FileNotFoundError):  # The last run's
                    os.remove(file)
        self.process = subprocess.Popen([os.path.join(self.folder, "UpgradeTest.exe"), GPU, mode, os.path.join(self.folder, "vulkan-1.dll"), upgraded, *(["chains", chains] if chains else ["seeds", seeds] if seeds else [scaling, start] if scaling else [])], cwd=self.folder,
                                        env=os.environ | ({"LUMA_TEST_CHAINS" if chains else "LUMA_TEST_SEEDS" if seeds else f"LUMA_TEST_{scaling.upper()}": "1"} if dll in (MODULE, MODULE_PUBLISHING) else {}) | ({"LUMA_TEST_SPLIT": "draws"} if start == "split" else {}),
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        for line in self.process.stdout:
            self.output.append(line)
            if line == "ready\n":
                self.ready.set()
        self.ready.set()

    def quit(self):
        with contextlib.suppress(OSError):
            self.process.stdin.close()
        try:
            self.process.wait(20)
        except subprocess.TimeoutExpired:
            write_dump(self.process, self.folder)
            self.process.kill()
            self.process.wait()
            check(f"{self.mode} {self.name}: the app quits in 20 seconds", False, f"pid {self.process.pid}")
        self.reader.join(5)
        lines = "".join(self.output)
        name = f"{self.mode}, upgrades {self.upgraded}{', ' + self.name + ' ' + (self.chains or self.seeds) if self.seeds or self.chains else ''}"
        check(name, self.process.returncode == 0 and "PASSED" in lines, f"exit code {self.process.returncode & 0xFFFFFFFF:#x}\n" + "".join(line for line in self.output if "  ok  " not in line))
        for part in re.findall(r"skipped: (.*)", lines):
            skip(f"{name}: {part}")
        for part in re.findall(r"  note: (.*)", lines):
            print(f"       {part}")
        print(f"       {lines.count('  ok  ')} images as they should be")

    def get_outputs(self):
        return os.path.join(self.folder, "Luma", "Cache", "Vulkan", "ShaderOutputs.bin")

    def get_scaled(self):
        return os.path.join(self.folder, "Luma", "Cache", "Vulkan", "ScaledImages.bin")

    def get_log(self):
        return read_log(self.folder)


def get_hash(shader):
    return int(HASHES[shader], 16)


# TwoPS draws to both of its targets, and only the second is named
SEEDS = f"0x{get_hash('ColorPS'):08X}, 0x{get_hash('TwoPS'):08X}:1, 0x{get_hash('AddCS'):08X}:u2, 0xNONSENSE"
CHAIN_SEEDS = dict.fromkeys(("first", "again", "direct"), f"0x{get_hash('ColorPS'):08X}")
CHAIN_SEEDS["dropped"] = CHAIN_SEEDS["first"] + f", 0x{get_hash('TwoPS'):08X}:1"  # Other rules: what the chains learned with the last ones is forgotten
outputs_of_chains = ""
LUMA = os.path.join(FOLDER, "Luma2", "vulkan-1.dll")
starts = [(mode, upgraded, LUMA, output) for mode, upgraded, output in (("classic", "on", "HDR10"), ("modern", "on", "scRGB"), ("classic", "off", "scRGB"), ("modern", "off", "scRGB"))]
starts.append(("modern", "buffer", LUMA, "scRGB", "first"))
starts.append(("modern", "buffer", LUMA, "scRGB", "", "first"))
# What needs the file of the ones before
later = [[("modern", "buffer", LUMA, "scRGB", "again"), ("modern", "buffer", LUMA, "scRGB", "", "again"), ("modern", "buffer", LUMA, "scRGB", "", "dropped")],
         [("modern", "buffer", LUMA, "scRGB", "", "direct")]]
if not lacks_changes(PUBLISHING, LUMA):
    starts.append(("modern", "buffer", PUBLISHING))
else:
    skip("the Publishing build, there's none with the Development one's changes")
if not any(lacks_changes(module, LUMA) for module in (MODULE, MODULE_PUBLISHING)):
    starts += [("modern", "buffer", MODULE_PUBLISHING, "scRGB", "first"), ("modern", "buffer", MODULE_PUBLISHING, "scRGB", "", "first")]
    later[0] += [("modern", "buffer", MODULE_PUBLISHING, "scRGB", "again"), ("modern", "buffer", MODULE_PUBLISHING, "scRGB", "", "again")]
    starts.append(("modern", "buffer", MODULE, "scRGB", "", "first"))
    starts += [(mode, upgraded, module, "scRGB", "", "", scaling) for scaling, upgraded in (("scaling", "off"), ("dimensions", "buffer"))
               for mode, module in (("classic", MODULE), ("modern", MODULE), ("modern", MODULE_PUBLISHING))]
    starts += [(mode, "buffer", module, "scRGB", "", "", "live") for mode, module in (("classic", MODULE), ("modern", MODULE), ("modern", MODULE_PUBLISHING))]
    starts += [(mode, "buffer", MODULE, "scRGB", "", "", "live", "split") for mode in ("classic", "modern")]
    starts += [(mode, "buffer", module, "scRGB", "", "", "resources", "first") for mode, module in (("classic", MODULE), ("modern", MODULE), ("modern", MODULE_PUBLISHING))]
    later[0] += [(mode, "buffer", MODULE, "scRGB", "", "", "resources", "again") for mode in ("classic", "modern")]
else:
    skip("resolution scaling, seeds and chains in Publishing, there are no builds of VulkanDrawTest with the Development one's changes")


def check_presented(name, app, image, tolerance, linear):
    found = texels(f"{name}: the presented swapchain", view="swapchain")
    if found is None:
        return
    texel = found[0, 100, 100, :3].astype(np.float64)
    if linear:  # Encoded as the game's format would have done it
        image = np.where(image <= 0.0031308, image * 12.92, 1.055 * image ** (1 / 2.4) - 0.055)
    if GPU == "amd" and f"the surface can't present {app.display}" in app.get_log():  # To a window on another GPU's display: SDR instead
        check(f"{name}: its values in SDR, the surface can't present {app.display}", np.abs(texel - image).max() < 0.01, (texel, image))
        return
    wanted = image**2.2 * 203 / 80
    check(f"{name}: its values in {app.display}", np.abs(displayed(app.display, texel) - wanted).max() < tolerance, (texel, displayed(app.display, texel), wanted))


def examine(app):
    """What Luma says of an app that's done with its images"""
    app.ready.wait(30)
    Harness.game = app.process
    log = app.get_log()
    name = f"{app.mode} {app.upgraded}"
    if app.upgraded == "buffer" or app.process.poll() is not None:
        return
    resources = (expect(f"{name}: status", "status").get("resources") or {})
    vulkan = resources.get("vulkan") or {}
    if app.upgraded == "off":
        check(f"{name}: nothing is upgraded", vulkan.get("images") == 0 and vulkan.get("converted_copies") == 0 and "upgraded to" not in log, vulkan)
        return
    # Only the swapchain's are left
    fallback = GPU == "amd" and f"the surface can't present {app.display}" in log
    images = resources.get("in_place", 0)
    check(f"{name}: the images left", 2 <= images <= 8 and vulkan.get("images") == images and resources.get("mirrors") == 0 and resources.get("method") == "InPlace", resources)
    check(f"{name}: the counters", vulkan.get("refused_images", 0) >= 1 and vulkan.get("converted_copies", 0) >= 8 and vulkan.get("unhandled_copies", 0) >= 2 and vulkan.get("pass_formats", 0) >= 2 and
          vulkan.get("shader_outputs") == 0, vulkan)
    # The first time Luma guesses the images of secondary command buffers wrong: once in TestSecondaries, once in TestModern, and one that runs twice.
    # One of each refused.
    check(f"{name}: the skipped secondary command buffers", (vulkan.get("skipped_secondaries"), vulkan.get("stale_secondaries")) == (5 if app.mode == "modern" else 4, 1), vulkan)
    # Both drivers write rgba8 images of another format as if it had none: the values don't tell
    check(f"{name}: the shader of the storage image", vulkan.get("patched_shaders", 0) > 0, vulkan)
    host_copies = ["the CPU copies to it directly"] if any("  ok  " in line and "an image for host copies" in line for line in app.output) else []
    missing = [reason for reason in SKIPPED + REASONS[app.mode] + host_copies if reason not in log]
    check(f"{name}: the log says what isn't upgraded", not missing, missing)
    refusals = re.findall(r"Luma's swapchain failed \((-\d+)\), creating the game's", log)
    check(f"{name}: the game's swapchain in place of a refused one", refusals == ["-2", "-3", "-3"], refusals)
    check(f"{name}: a format that isn't one", "NONSENSE isn't a format" in log)
    # Without the replacements the other runs write to the same folder: composition decodes what's above white by whether the game has any
    expect(f"{name}: an unload", "reload_shaders", unload=True)
    # What's presented of the app's image: above its white
    if HDR and not fallback:
        # A step of 10 bit PQ is over 1% there, and the matrix adds up those of the channels
        check_presented(name, app, np.array([1.25, 0.5, 0.25]), 0.12 if app.display == "HDR10" else 0.03, linear=app.mode == "modern")
    elif HDR:
        print(f"  {name}: no HDR output here")


def is_scaling_offered(name):
    settings = expect(f"{name}: settings", "get_settings").get("settings", [])
    return any(setting["key"] == "Luma.Resources.Scaling" and setting["visible_in_context"] for setting in settings)


def examine_scaling(app):
    app.ready.wait(30)
    if app.publishing or app.process.poll() is not None:
        return
    Harness.game = app.process
    name, log = f"{app.mode} scaling", app.get_log()
    reasons = ["a secondary command buffer doesn't tell its pass's render area", "their pass began with a smaller render area", "the driver refused a pipeline with its viewport dynamic"]
    check(f"{name}: the log says once why draws keep the game's viewport", all(log.count(reason) == 1 for reason in reasons), [log.count(reason) for reason in reasons])
    scaling = (expect(f"{name}: status", "status").get("resources") or {}).get("scaling") or {}
    check(f"{name}: status", scaling.get("mode") == "Viewports Only" and scaling.get("viewport_rescales", 0) > 0 and scaling.get("scissor_rescales", 0) > 0 and scaling.get("cross_thread_overlaps", 0) > 0, scaling)
    check(f"{name}: the setting is offered", is_scaling_offered(name), scaling)
    expect(f"{name}: capture", "trace_capture")
    entries = [entry for entry in expect(f"{name}: trace list", "trace_list", limit=100).get("entries", []) if entry.get("hash") == f"0x{get_hash('ColorPS'):08X}" and entry.get("scaled")]
    if check(f"{name}: the draw in the window", len(entries) == 1, entries):
        entry = expect(f"{name}: the draw's details", "trace_get", index=entries[0]["index"])
        wanted = {"viewports_scaled": True, "viewports": [[0, 0, 64, 36, 0.25, 0.75]], "original_viewports": [[4, 2, 32, 18, 0.25, 0.75]],
                  "scissors_scaled": True, "scissor_rects": [[0, 0, 64, 36]], "original_scissor_rects": [[0, 4, 30, 30]]}
        check(f"{name}: both viewports and scissors", all(entry.get(key) == value for key, value in wanted.items()), {key: entry.get(key) for key in wanted})


def examine_dimensions(app):
    """Images made in the size of the rules"""
    app.ready.wait(30)
    if app.publishing or app.process.poll() is not None:
        return
    Harness.game = app.process
    name, log = f"{app.mode} dimensions", app.get_log()
    reasons = ["a 52x28 image keeps its size, only the width and the height of a 2D image can change", "a 60x28 image keeps its size, it has more mips than the new one can have",
               "a 62x28 image keeps its size, the device can't make it in 100000x100000", "a 48x28 image shaders can write to as a storage image is resized",
               "the 50x30 images like one of VkFormat 37 keep their size from their next creation on, a pass draws to it and to one that isn't resized alike",
               "the 80x44 images like one of VkFormat 37 keep their size from their next creation on, a pass draws to it and to one that isn't resized alike",
               "a 48x28 image keeps its size, its memory is also another image's"]
    check(f"{name}: the log says once what isn't resized", all(log.count(reason) == 1 for reason in reasons), [log.count(reason) for reason in reasons])
    resources = expect(f"{name}: status", "status").get("resources") or {}
    scaling = resources.get("scaling") or {}
    check(f"{name}: status", resources.get("in_place_resized") == 1 and scaling.get("scaled_mirrors") == 0 and all(scaling.get(counter, 0) > 0 for counter in ("viewport_rescales", "scissor_rescales", "copy_box_rescales", "clear_rect_rescales", "scaled_blits")), resources)
    expect(f"{name}: capture", "trace_capture")
    entries = [entry for entry in expect(f"{name}: trace list", "trace_list", limit=100).get("entries", []) if entry.get("hash") == f"0x{get_hash('ColorPS'):08X}" and entry.get("scaled")]
    if check(f"{name}: the draw to the resized image", len(entries) == 1, entries):
        entry = expect(f"{name}: the draw's details", "trace_get", index=entries[0]["index"])
        wanted = {"viewports_scaled": True, "viewports": [[8, 4, 64, 36, 0.25, 0.75]], "original_viewports": [[4, 2, 32, 18, 0.25, 0.75]],
                  "scissors_scaled": True, "scissor_rects": [[0, 8, 60, 60]], "original_scissor_rects": [[0, 4, 30, 30]]}
        check(f"{name}: both viewports and scissors", all(entry.get(key) == value for key, value in wanted.items()), {key: entry.get(key) for key in wanted})
        Harness.details_of(f"{name}: both sizes", entries[0]["index"], rtvs={"size": [96, 56, 1, 1], "in_place_game_size": [48, 28, 1, 1], "mirror_origin": "CustomDim"})
        read = expect(f"{name}: a readback", "read_resource", preview=False, index=entries[0]["index"])
        if read:
            texels = luma.load_readback(read["path"])[0][0]
            check(f"{name}: all of the image is read", texels.shape[:2] == (56, 96) and texels[8, 8, 0] > 0.99 and texels[7, 8, 0] < 0.5 and texels[39, 59, 0] > 0.99 and texels[39, 60, 0] < 0.5, texels.shape)
    setting = expect(f"{name}: the setting", "set_setting", name="Luma.Resources.Scaling", value=False)
    check(f"{name}: the setting waits for the next start", "restart" in str(setting).lower(), setting)
    expect(f"{name}: the setting", "set_setting", name="Luma.Resources.Scaling", value=True)


def examine_resources(app):
    """The scaled chain: its images have the output's size once the game makes them again, and in the next start from the first"""
    app.ready.wait(30)
    if app.publishing or app.process.poll() is not None:
        return
    Harness.game = app.process
    name, log, first = f"{app.mode} resources, {app.start}", app.get_log(), app.start == "first"
    # Of each kind that's scaled or kept: color, depth, the two of TwoPS, bloom, the copy, the storage image, the multisampled one and what it's resolved to, the
    # shared one, the pair, and the one drawn to before Luma knows it
    known = re.search(r"Scaling: (\d+) kinds of images are known", log)
    check(f"{name}: a start reads the file" if not first else f"{name}: nothing is known", (known is None) if first else (known is not None and int(known[1]) == 13), known and known[0])
    reasons = ["image keeps its size, its memory is also another image's", "a 320x180 image shaders can write to as a storage image is resized",
               "keep their size from their next creation on, a pass draws to it"]
    check(f"{name}: the log says what isn't scaled", all(reason in log for reason in (reasons if first else reasons[1:2])), [reason for reason in reasons if reason not in log])
    learned = "a 320x180 image of VkFormat 37 (Seed" in log and "(DirectChain" in log and "(IndirectChain" in log
    check(f"{name}: the log says what's learned", learned == first, [line for line in log.splitlines() if "Scaling:" in line])
    resources = expect(f"{name}: status", "status").get("resources") or {}
    scaling = resources.get("scaling") or {}
    check(f"{name}: status", scaling.get("mode") == "Resources & Viewports" and scaling.get("scaled_mirrors") == 1 and scaling.get("waiting") == 1 and resources.get("in_place_resized") == 1 and
          all(scaling.get(counter, 0) > 0 for counter in ("viewport_rescales", "scissor_rescales", "copy_box_rescales", "clear_rect_rescales", "scaled_blits")), resources)
    check(f"{name}: the setting is offered", is_scaling_offered(name))
    check(f"{name}: the app traced its first frame", "Trace: captured" in log, log[-2000:])
    if first:
        deadline = time.time() + Harness.LIMIT_SECONDS
        # A job of low priority writes it after each kind: the app may only end once it has them all. KnownHeader, then the ScaledKinds.
        count_kinds = lambda: (os.path.getsize(app.get_scaled()) - 8) // 72 if os.path.exists(app.get_scaled()) else 0
        while count_kinds() < 13 and time.time() < deadline:
            time.sleep(0.02)
        check(f"{name}: the kinds are kept in a file", count_kinds() == 13, count_kinds())
    expect(f"{name}: capture", "trace_capture")
    entries = expect(f"{name}: the scaled draws", "trace_list", limit=100, scaled_only=True).get("entries", [])
    if check(f"{name}: only the frame's draw is scaled", [entry.get("hash") for entry in entries] == [f"0x{get_hash('ColorPS'):08X}"], entries):
        Harness.details_of(f"{name}: both sizes", entries[0]["index"], rtvs={"size": [640, 360, 1, 1], "in_place_game_size": [320, 180, 1, 1], "in_place_from": "R8G8B8A8_UNORM", "mirror_origin": "Seed"})
        entry = expect(f"{name}: the draw's details", "trace_get", index=entries[0]["index"])
        check(f"{name}: its viewport", entry.get("viewports") == [[8, 4, 64, 36, 0.25, 0.75]] and entry.get("scissor_rects") == [[0, 8, 60, 60]], entry)


def examine_live(app):
    """The app goes on with its frames while the setting changes"""
    app.ready.wait(60)
    if app.publishing or app.process.poll() is not None:
        return
    Harness.game = app.process
    name = f"{app.mode} {app.name}"

    def get_live():
        return ((expect(f"{name}: status", "status").get("resources") or {}).get("vulkan") or {}).get("live") or {}

    def wait_for(what, condition):
        deadline = time.time() + Harness.LIMIT_SECONDS
        while not condition(live := get_live()) and time.time() < deadline and app.process.poll() is None:
            time.sleep(0.02)
        check(f"{name}: {what}", condition(live), live)

    def is_made(image):
        return image.get("game_format") == "R8G8B8A8_UNORM" and image.get("format") == "R16G16B16A16_FLOAT" and image["game"] != image["current"] and not image.get("reason")

    def get_target():
        expect(f"{name}: capture", "trace_capture")
        entries = [entry for entry in expect(f"{name}: trace list", "trace_list", limit=100).get("entries", []) if entry.get("hash") == f"0x{get_hash('ColorPS'):08X}"]
        return entries[-1]["index"] if check(f"{name}: the draws in the trace", entries, entries) else None

    def is_on(live):
        return live.get("switched", 0) >= 2 and live.get("behind") == 1 and sum(map(is_made, live["images"])) >= 2 and any("multisampled" in image.get("reason", "") for image in live["images"])

    wait_for("the images made again, and why one isn't", is_on)
    if (index := get_target()) is not None:
        Harness.details_of(f"{name}: the target", index, rtvs={"in_place_from": "R8G8B8A8_UNORM"})
    setting = expect(f"{name}: the setting off", "set_setting", name="Luma.Resources.Upgrades", value=False)
    check(f"{name}: the setting doesn't wait for the next start", not setting.get("restart_pending"), setting)
    wait_for("the game's images again", lambda live: live.get("switched") == 0 and live.get("behind") == 0 and live.get("mb") == 0)
    if (index := get_target()) is not None:
        rtv = (expect(f"{name}: the draw's details", "trace_get", index=index).get("rtvs") or [{}])[0]
        check(f"{name}: the target is the game's", "in_place_from" not in rtv, rtv)
    expect(f"{name}: the setting on", "set_setting", name="Luma.Resources.Upgrades", value=True)
    wait_for("the images made again", is_on)
    log = app.get_log()
    check(f"{name}: the log", all(line in log for line in ("images follow the settings", "images keep their format or size until the game makes them again")))
    if app.start == "split":
        check(f"{name}: the module split the command buffers", "DrawTest: 10 splits" in log)
        refused = {line.split("DrawTest: no split, ")[1] for line in log.splitlines() if "DrawTest: no split, " in line}
        check(f"{name}: but for the kept one", refused <= {"the game may submit it again while it runs"}, refused)


def examine_publishing(app):
    """Without the dev MCP: the app checks its images, and the next start needs the file"""
    app.ready.wait(30)
    name, known = f"{app.mode} {app.name}, {app.chains or app.seeds}", 10 if app.chains else 6
    if app.process.poll() is None:
        check(f"{name}: the outputs are in a file" if "first" in (app.chains, app.seeds) else f"{name}: a start reads the file",
              wait_for_outputs(app, known) if "first" in (app.chains, app.seeds) else get_known(known) in app.get_log())


# What the shaders draw to: learned in a start, there from the next one on
def examine_seeds(seeds, start):
    seeds.ready.wait(30)
    Harness.game = seeds.process
    if seeds.process.poll() is not None:
        return
    vulkan = (expect(f"seeds, {start}: status", "status").get("resources") or {}).get("vulkan") or {}
    log = seeds.get_log()
    # Of ColorPS the target, the one with another usage, the storage image and the half of the swapchain, of TwoPS the second target, of AddCS its storage image
    known = vulkan.get("shader_outputs", 0)
    check(f"seeds, {start}: the outputs known", known == 6, vulkan)
    check(f"seeds, {start}: a shader that isn't one", "0xNONSENSE isn't a shader's hash and slot" in log)
    check(f"seeds, {start}: a format that isn't upgraded", "image of VkFormat 100, which isn't one Luma upgrades" in log)
    if start == "first":
        check("seeds: the log says when they're upgraded", "are upgraded when the game makes them again" in log)
        check("seeds: a storage image waits for the next start", "which they can't before the next start" in log)
        check("seeds: they're kept in a file", wait_for_outputs(seeds, known))
    else:
        check("seeds: a start reads the file", get_known(known) in log)


def get_known(count):
    return f"{count} kinds of images are known as the output of the game's shaders or copies"


def wait_for_outputs(app, known):
    """A job writes them, the last one after the last draw: 8 bytes and 56 for each"""
    deadline = time.time() + Harness.LIMIT_SECONDS
    while time.time() < deadline:
        if os.path.exists(app.get_outputs()) and os.path.getsize(app.get_outputs()) == 8 + 56 * known:
            return True
        time.sleep(0.02)
    return False


# What the images upgraded through copies and draws are, with what UpgradeTest.cpp's TestChains makes in four rounds
CHAINED = {
    # Per start: the mode, what the file had, and how many images were made upgraded by a copy and by a draw or dispatch. The multisampled image and the
    # shader's target are the seeds, two of the ten kinds.
    "first": ("Direct & Indirect", None, 7, 8),
    "again": ("Direct & Indirect", 10, 16, 16),
    "direct": ("Direct", 10, 16, 0),
    "dropped": ("Direct & Indirect", 2, 11, 12),
}


def examine_chains(app):
    global outputs_of_chains
    app.ready.wait(30)
    Harness.game = app.process
    if app.traced:
        return check("chains, traced: the app traced its frames", app.get_log().count("Trace: captured") == 3, app.get_log()[-2000:])
    if app.process.poll() is not None:
        return
    name, (mode, read, direct, indirect) = f"chains, {app.chains}", CHAINED[app.chains]
    resources = expect(f"{name}: status", "status").get("resources") or {}
    chains, known = resources.get("chains") or {}, (resources.get("vulkan") or {}).get("shader_outputs")
    check(f"{name}: the kinds of images known", known == 10, resources.get("vulkan"))
    check(f"{name}: what they passed on", (chains.get("mode"), chains.get("direct_propagations"), chains.get("indirect_propagations")) == (mode, direct, indirect), chains)
    if read is not None:
        check(f"{name}: a start reads the file", get_known(read) in app.get_log())
    if app.chains == "first":
        check(f"{name}: they're kept in a file", wait_for_outputs(app, known))
        outputs_of_chains = os.path.join(FOLDER, f"{GPU}-upgrades", "ChainOutputs.bin")
        shutil.copyfile(app.get_outputs(), outputs_of_chains)
    if app.chains != "again":
        return
    # Why each image is upgraded, in the trace
    shader = get_hash("SamplePS")
    expect(f"{name}: capture", "trace_capture")
    entries = [entry for entry in expect(f"{name}: trace list", "trace_list", limit=100).get("entries", []) if entry.get("hash") == f"0x{shader:08X}"]
    if check(f"{name}: the draw that goes on", len(entries) == 1, entries):
        Harness.details_of(f"{name}: the draw's images", entries[0]["index"], rtvs={"in_place_from": "R8G8B8A8_UNORM", "mirror_origin": "IndirectChain", "mirror_origin_shader": f"0x{shader:08X}"},
                           srvs={"in_place_from": "R8G8B8A8_UNORM", "mirror_origin": "Seed", "mirror_origin_shader": f"0x{get_hash('ColorPS'):08X}"})


# After the others are done: every app that starts or reloads meanwhile reads the replacement
def examine_linked(app):
    """The app draws the swapchain's image with a pipeline linked from libraries, only their create infos have its shaders"""
    if app.process.poll() is not None or not HDR or any("skipped: pipeline libraries" in line for line in app.output):
        return
    Harness.game = app.process
    try:
        replace(f"{GPU}_linked", f"0x{get_hash('ColorPS'):08X}", "ps", "float4 main() : SV_Target0 { return float4(0.25, 0.5, 0.75, 1.0); }\n")
        expect("a linked pipeline: a reload", "reload_shaders")
        # Composition takes the output of a game with replaced shaders as the space they declare (gamma), whatever the swapchain's format
        check_presented("a linked pipeline with a replaced shader", app, np.array([0.25, 0.5, 0.75]), 0.03, linear=False)
    finally:
        Harness.remove_replacements()


def check_mistake():
    """A validation error ends an app before its submit (Validation.hpp). Nothing here depends on the gpu."""
    files = [os.path.join(FOLDER, "UpgradeTest.exe"), LUMA]
    folder = make_run_folder(os.path.join(FOLDER, f"{GPU}-upgrades", "mistake"), files)
    for file in ("ReadCS.spv", "AddCS.spv"):
        shutil.copyfile(os.path.join(FOLDER, file), os.path.join(folder, file))
    result = subprocess.run([os.path.join(folder, "UpgradeTest.exe"), GPU, "modern", os.path.join(folder, "vulkan-1.dll"), "buffer", "mistake"], cwd=folder, stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", timeout=Harness.LIMIT_SECONDS)
    lines = [line for line in result.stdout.splitlines() if line]
    ended = result.returncode == 1 and "the mistake" in lines and "recorded" not in lines and "VUID-vkCmdFillBuffer-size-00026" in result.stdout and lines[-1].startswith("FAILED: ended at a validation error")
    check("a validation error ends the app before its submit", ended, result.stdout)


if GPU == "nvidia":
    check_mistake()
    if failures:
        sys.exit(1)  # The other apps rely on it
# AMD's one after another, and none after one that failed: a driver in trouble takes the whole PC down
for group in [[start] for group in (starts, *later) for start in group] if GPU == "amd" else [starts, *later]:
    apps = [App(*start) for start in group]
    try:
        for app in apps:
            {"live": examine_live, "scaling": examine_scaling, "dimensions": examine_dimensions, "resources": examine_resources}[app.scaling](app) if app.scaling else examine_publishing(app) if app.publishing and (app.chains or app.seeds) else examine_chains(app) if app.chains else examine_seeds(app, app.seeds) if app.seeds else examine(app)
        for app in apps:
            if app.mode == "modern" and app.upgraded == "on":
                examine_linked(app)
    finally:
        for app in apps:
            try:
                app.quit()
            except Exception as error:  # The others still have to
                check(f"{app.mode} {app.name}: its end", False, repr(error))
    if GPU == "amd" and failures:
        print("  the apps after it weren't run")
        break
finish()
