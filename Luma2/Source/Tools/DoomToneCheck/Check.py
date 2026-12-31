"""DOOM (2016): Luma's tonemap and final pass against the game's own, on the CPU (see Spirv.py). No game and no GPU.

    python Check.py <captured frame's folder> [--step 4]

The folder has the game's shaders as decompiled by spirv-cross (F600527E.hlsl, 49CBC37F.hlsl, and the compute ones, CB514BD3.hlsl and
D57DFEB6.hlsl, with their .spv), the SPIR-V of the UI's that show the last image (LAST_IMAGE_UI's hashes), of the videos (VIDEOS) and of the outlines (OUTLINES), and "live": what the two passes read and wrote in
the game, saved by the dev MCP. Each file is from another frame. VULKAN_SDK: for dxc.
CanvasCheck.cpp has the C++ side: the 16 bit canvas, the videos' mark and the shaders that are clamped. Needs Visual Studio."""
import argparse
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import time

import numpy as np

import Native
import Spirv

F32 = np.float32
LUMA2 = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "DOOM 2016", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
SETTINGS = (7, 13)
LUMINANCE = np.array([0.2126, 0.7152, 0.0722])
SDR, HDR, SDR_IN_HDR = 0, 1, 2
CBUFFER, UAV = 48, 96  # Where Core moves its own shaders' b0 and u0 (Compiler::OWN_SPIRV_*_SHIFT)
# The game's hash, and the bindings of the last image and of the textures it's multiplied or moved by
LAST_IMAGE_UI = {"UIGaussianBlur": ("C2AD3387", 3, ()), "UIHorizontalBlur": ("65496A06", 3, ()), "UIFrostedGlass": ("1910C2FB", 4, (3,)), "UIMagnifier": ("AA02113A", 4, (3, 5))}
# Also VideoAdditive and VideoColorBlend: the videos added to the UI or the world, or in a color
VIDEOS = {"Video": "337E3D53", "VideoAdditive": "3F9B321E", "VideoColorBlend": "B8011355"}
# The outlines and glows around objects: the binding of their mask, and of the scene's depth if they have it
OUTLINES = {"OutlineSobel": ("225D79E2", 1, 2), "OutlineFill": ("33B1CC9D", 1, None), "OutlineVision": ("5C264147", 2, 3), "OutlineInteract": ("86AC7A5A", 2, 3),
            "OutlineShimmer": ("8DFE7CDA", 2, None), "OutlineEcho": ("B017ACCB", 2, 3), "OutlineLockOn": ("D393F556", 1, 2), "OutlineElectric": ("ED29EB75", 2, None)}
failures = []
transparent = set()  # What wrote an alpha other than 1


def check(name, passed, detail=""):
    print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
    if not passed:
        failures.append(name)


def opaque(name, output):
    """The color of a pass that writes the scene or the canvas: an upgraded image has an alpha, where R11G11B10_FLOAT reads as 1"""
    if not (output[:, 3] == 1).all():
        transparent.add(name)
    return output[:, :3]


# ---- Shaders ----

def compile_all(folder, output):
    dxc = os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe")
    defines = ["_VULKAN=1"] + [f"LUMA_{name}_CB_INDEX=b{slot}, space7" for name, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]
    sources = {
        "tonemap": os.path.join(GAME, "Tonemap_0xF600527E_0x8E5C37DB.ps_5_0.hlsl"),
        "final": os.path.join(GAME, "Final_0x49CBC37F_0x7084C05A.ps_5_0.hlsl"),
        "tonemap_cs": os.path.join(GAME, "TonemapCompute_0xCB514BD3_0xA45A133F.cs_5_0.hlsl"),
        "final_cs": os.path.join(GAME, "FinalCompute_0xD57DFEB6_0x0E532E71.cs_5_0.hlsl"),
        "composition": os.path.join(CORE, "Core", "Luma_DisplayComposition.ps_5_0.hlsl"),
    }
    files = {file.split("_")[0]: os.path.join(GAME, file) for file in os.listdir(GAME)}
    sources |= {name: files[name] for name in (*LAST_IMAGE_UI, *VIDEOS, *OUTLINES, "Copy")}
    # Luma's own passes, as Core compiles them
    own = {"luma_final": "Luma_DOOM_Final.hlsl", "luma_final_cs": "Luma_DOOM_Final.hlsl", "luma_tonemap": "Luma_DOOM_Tonemap.hlsl", "luma_tonemap_cs": "Luma_DOOM_Tonemap.hlsl", "luma_dither": "Luma_DOOM_Tonemap.hlsl"}
    sources |= {name: os.path.join(GAME, file) for name, file in own.items()}
    for name, file in (("game_tonemap", "F600527E.hlsl"), ("game_final", "49CBC37F.hlsl"), ("game_tonemap_cs", "CB514BD3.hlsl"), ("game_final_cs", "D57DFEB6.hlsl")):
        with open(os.path.join(folder, file)) as source:
            text = source.read()
        text = re.sub(r"^(Texture2D|SamplerState)", r"[[vk::combinedImageSampler]] \1", text, flags=re.M)
        text = re.sub(r"(float4 vofi_TexCoord0 : TEXCOORD2)", r"[[vk::location(2)]] \1", text)
        sources[name] = os.path.join(output, name + ".hlsl")
        with open(sources[name], "w") as patched:
            patched.write(text)
    jobs = {}
    for name, source in sources.items():
        # Luma's own passes have no combined samplers: their bindings are moved apart
        shifts = ["-fvk-s-shift", "32", "all"] if name == "composition" else []
        if name in own:
            shifts = ["-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", "64", "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format", "-D", f"COMPUTE={int(name.endswith('_cs'))}"]
        entry = "dither_ps" if name == "luma_dither" else "main"
        for development in (0, 1):
            command = [dxc, "-T", "cs_6_0" if name.endswith("_cs") else "ps_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", *shifts, "-I", GAME, "-I", CORE, source, "-Fo", os.path.join(output, name + "1" * development)]
            command += [] if name.startswith("game_") else ["-WX"]
            for define in [*defines, f"DEVELOPMENT={development}"]:
                command += ["-D", define]
            jobs[name, development] = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for (name, development), job in jobs.items():
        messages = job.communicate()[0]
        check(f"{name}, DEVELOPMENT {development}: compiles without warnings", job.returncode == 0, messages[:600])
        assert job.returncode == 0, name
    shaders = {name: Spirv.Shader(os.path.join(output, name)) for name in sources}
    # The game's own, without their functions and loops
    for name, game in {**{name: game for name, (game, _, _) in (LAST_IMAGE_UI | OUTLINES).items()}, **VIDEOS}.items():
        optimized = os.path.join(output, game)
        tools = os.path.join(os.environ["VULKAN_SDK"], "Bin")
        text = subprocess.run([os.path.join(tools, "spirv-dis.exe"), os.path.join(folder, game + ".spv")], check=True, capture_output=True, text=True).stdout
        text = re.sub(r"(OpLoopMerge \S+ \S+) None", r"\1 Unroll", text)  # The optimizer only unrolls what asks for it
        subprocess.run([os.path.join(tools, "spirv-as.exe"), "--target-env", "vulkan1.0", "--preserve-numeric-ids", "-o", optimized], input=text, check=True, text=True)
        subprocess.run([os.path.join(tools, "spirv-opt.exe"), "-O", "--loop-unroll", "-O", "--loop-unroll", "-O", optimized, "-o", optimized], check=True)
        shaders["game_" + name] = Spirv.Shader(optimized)
    # As the game has them, only to compare what they bind
    return shaders | {name: Spirv.Shader(os.path.join(folder, file)) for name, file in (("spv_tonemap_cs", "CB514BD3.spv"), ("spv_final_cs", "D57DFEB6.spv"))}


# ---- The captured frame ----

def decode_float(bits, mantissa_bits):
    exponent, mantissa = (bits >> mantissa_bits) & 31, bits & ((1 << mantissa_bits) - 1)
    return np.where(exponent == 0, mantissa * 2.0 ** (-14 - mantissa_bits), (1 + mantissa / (1 << mantissa_bits)) * 2.0 ** (exponent.astype(F32) - 15)).astype(F32)


def quantize(color):
    """To R11G11B10_FLOAT, to the nearest"""
    steps = np.exp2(np.floor(np.log2(np.maximum(color, 2.0 ** -14))) - np.array([6, 6, 5]))
    return np.round(color / steps) * steps


def load_image(live, name, pixels=None):
    """pixels: only those, (y, x)"""
    with open(os.path.join(live, name + ".json")) as file:
        info = json.load(file)
    path, width, height, kind = os.path.join(live, name + ".bin"), info["width"], info["height"], info["format"]
    if kind.startswith("BC"):
        return load_compressed(path, width, height, int(kind[2]))
    raw = np.fromfile(path, np.uint8 if kind == "R8_UNORM" else np.uint32).reshape(height, width)
    raw = raw if pixels is None else raw[pixels]
    image = np.ones((*raw.shape, 4), F32)
    if kind == "R11G11B10_FLOAT":
        image[..., 0], image[..., 1], image[..., 2] = decode_float(raw & 2047, 6), decode_float((raw >> 11) & 2047, 6), decode_float(raw >> 22, 5)
    elif kind in ("R8G8B8A8_UNORM", "B8G8R8A8_UNORM"):
        for i, shift in enumerate((0, 8, 16, 24) if kind[0] == "R" else (16, 8, 0, 24)):
            image[..., i] = ((raw >> shift) & 255) / F32(255)
    elif kind == "D24_UNORM_S8_UINT":
        image[..., 0] = (raw & 0xFFFFFF) / F32(0xFFFFFF)
    elif kind == "R8_UNORM":
        image[..., 0] = raw / F32(255)
    else:
        raise NotImplementedError(kind)
    return image


def load_compressed(path, width, height, version):
    import io

    from PIL import Image
    with open(path, "rb") as file:
        data = file.read()
    # A DDS file around it: BC1, BC3 and BC7 by their DXGI format
    dxgi = {1: 71, 3: 77, 7: 98}[version]
    pixel_format = struct.pack("<2I4s5I", 32, 4, b"DX10", 0, 0, 0, 0, 0)
    header = b"DDS " + struct.pack("<7I44x", 124, 0x81007, height, width, len(data), 0, 1) + pixel_format + struct.pack("<5I", 0x1000, 0, 0, 0, 0) + struct.pack("<5I", dxgi, 3, 0, 1, 0)
    return np.asarray(Image.open(io.BytesIO(header + data)).convert("RGBA"), F32) / 255


def load_constants(live, name):
    with open(os.path.join(live, name + ".json")) as file:
        rows = json.load(file)["rows"]
    return b"".join(struct.pack("<4I", *(int(word, 16) for word in row.split("|")[1].split())) for row in rows)


def load_pass(live, shader):
    with open(os.path.join(live, shader + ".json")) as file:
        info = json.load(file)
    wraps = {s["slot"]: tuple(axis == "WRAP" for axis in s["address"].split()[:2]) for s in info["samplers"]}
    textures = {s["slot"]: Spirv.Texture(load_image(live, f"{shader}_srv{s['slot']}"), wraps.get(s["slot"], (False, False))) for s in info["srvs"]}
    buffers = {b["slot"]: load_constants(live, f"{shader}_cb{b['slot']}") for b in info["cbs"] if b["stage"] == "PS"}
    return buffers, textures


# ---- Luma's side ----

class Mod:
    def __init__(self, shaders):
        self.shaders = shaders

    def settings(self, shader, mode=HDR, peak=1000.0, game=203.0, ui=203.0, tonemap=1, dithering=0, **other):
        if mode == SDR:
            peak = game = ui = 80.0
        values = {"DisplayMode": mode, "PeakWhiteNits": peak, "GamePaperWhiteNits": game, "UIPaperWhiteNits": ui, "FrameIndex": 7}
        values |= {"PostProcessSpaceType": 0, "VanillaEncodingType": 1, "GammaCorrectionType": 1, "GamutMappingType": 0, "UIDrawType": 2, "Stages": 63}  # As in Main.cpp
        values |= {"HDRTonemap": tonemap, "Exposure": 1, "Contrast": 1, "Saturation": 1, "Blowout": 1, "ColorGradingIntensity": 1, "BloomIntensity": 1, "VignetteIntensity": 1, "Dithering": dithering, "HideGameplayUI": 0, "VideoAutoHDREnable": 0, "VideoAutoHDRBoost": 0.5, "PackedCanvas": 0}
        values |= other
        if shader == "composition":
            values = {k: v for k, v in values.items() if k not in GAME_SETTINGS}
        return self.shaders[shader].pack(SETTINGS, values)

    def signal(self, canvas, **settings):
        """What Luma's composition writes to the swapchain of the final pass' output (count x 3): PQ BT.2020 in HDR, code values for a 2.2 display in SDR"""
        shader = self.shaders["composition"]
        count = len(canvas)
        hdr = settings.get("mode", HDR) != SDR
        image = np.ones((1, count, 4), F32)
        image[0, :, :3] = canvas
        composition = shader.pack((7, 10), {"OutputEncoding": 1 if hdr else 2, "Stages": 63, "SourceScale": [1, 1], "InputMode": 0})
        buffers = {SETTINGS: self.settings("composition", **settings), (7, 10): composition, (7, 12): bytes(4096)}
        x = np.arange(count, dtype=F32) + F32(0.5)
        return shader.run(count, buffers, {0: Spirv.Texture(image)}, [x, F32(0.5), F32(0.5), F32(1)])[0][:, :3].astype(np.float64)

    def nits(self, canvas, **settings):
        """What the display shows of it, linear BT.709"""
        output = self.signal(canvas, **settings)
        if settings.get("mode", HDR) == SDR:
            return output ** 2.2 * 80
        root = np.maximum(output, 0) ** (1 / 78.84375)
        bt2020 = 10000 * (np.maximum(root - 0.8359375, 0) / (18.8515625 - 18.6875 * root)) ** (1 / 0.1593017578125)
        return bt2020 @ np.array([[1.660491, -0.587641, -0.07285], [-0.12455, 1.1329, -0.008349], [-0.018151, -0.100579, 1.11873]]).T


GAME_SETTINGS = ("HDRTonemap", "Exposure", "Contrast", "Saturation", "Blowout", "ColorGradingIntensity", "BloomIntensity", "VignetteIntensity", "Dithering", "HideGameplayUI", "VideoAutoHDREnable", "VideoAutoHDRBoost", "PackedCanvas")


def grid(width, height, step):
    y, x = np.meshgrid(np.arange(step // 2, height, step), np.arange(step // 2, width, step), indexing="ij")
    x, y = x.ravel(), y.ravel()
    return x, y, [x.astype(F32) + F32(0.5), y.astype(F32) + F32(0.5), F32(0.5), F32(1)]


def ramp_inputs(buffers, colors, **constants):
    """The tonemap's inputs for colors (count x 3) that reach the grade as they are, in a row of pixels. constants: rows of cb 2 to change."""
    count = len(colors)
    image = np.ones((1, count, 4), F32)
    image[0, :, :3] = colors
    high = np.frombuffer(buffers[2], F32).reshape(-1, 4).copy()
    high[0] = [0, 0, 1 / count, 1]
    high[1] = [0, 1, 0, 5]  # No vignette
    high[4] = [1, 0, 0.5625, 0]
    for row, value in constants.items():
        high[int(row[1:])] = value
    textures = {i: Spirv.Texture(np.zeros((1, 1, 4), F32)) for i in range(4, 19)}
    textures[4] = Spirv.Texture(np.full((1, 1, 4), F32(127 / 255)))
    textures[5] = Spirv.Texture(image)
    position = [np.arange(count, dtype=F32) + F32(0.5), F32(0.5), F32(0.5), F32(1)]
    return count, {2: high.tobytes(), 3: buffers[3]}, textures, position, {2: [F32(1), F32(0), F32(0), F32(1)]}


def encode_srgb(x):
    return np.where(x <= 0.0031308, x * 12.92, 1.055 * np.maximum(x, 1e-9) ** (1 / 2.4) - 0.055)


def shown(linear):
    """The game's linear output, as its sRGB code values look on a 2.2 display"""
    return encode_srgb(linear) ** 2.2


def hue(color):
    """OKLab's, in degrees, and its chroma"""
    lms = np.cbrt(np.maximum(color, 0) @ np.array([[0.4122214708, 0.5363325363, 0.0514459929], [0.2119034982, 0.6806995451, 0.1073969566], [0.0883024619, 0.2817188376, 0.6299787005]]).T)
    lab = lms @ np.array([[0.2104542553, 0.7936177850, -0.0040720468], [1.9779984951, -2.4285922050, 0.4505937099], [0.0259040371, 0.7827717662, -0.8086757660]]).T
    return np.degrees(np.arctan2(lab[:, 2], lab[:, 1])), np.hypot(lab[:, 1], lab[:, 2])


# ---- Checks ----

def check_interface(shaders):
    for name in ("tonemap", "final"):
        game, ours = shaders["game_" + name], shaders[name]
        theirs, mine = game.bindings(), ours.bindings()
        settings = mine.pop(SETTINGS, None)
        check(f"{name}: the game's bindings, and Luma's settings in set 7", theirs == mine and settings is not None, f"{len(mine)} + 1")
        check(f"{name}: the game's inputs and outputs", game.locations(1) == ours.locations(1) and game.locations(3) == ours.locations(3), f"{ours.locations(1)} -> {ours.locations(3)}")


    for name in ("tonemap_cs", "final_cs"):
        game, ours = shaders["spv_" + name], shaders[name]
        theirs, mine = game.bindings(), ours.bindings()
        settings = mine.pop(SETTINGS, None)
        # The game's image is in R11G11B10_FLOAT or upgraded: without a format of the shader's
        image = next(slot for slot, kind in theirs.items() if isinstance(kind, tuple) and kind[0] == "storage image")
        same = mine.pop(image, None) == ("storage image", 0) and theirs.pop(image) != ("storage image", 0) and theirs == mine
        check(f"{name}: the game's bindings and group size, an image of any format, and Luma's settings in set 7", same and settings is not None and game.local_size == ours.local_size, f"{len(mine)} + 2, {ours.local_size}")
    for name, slot in (("luma_tonemap_cs", UAV + 1), ("luma_final_cs", UAV)):
        image = shaders[name].bindings().get((0, slot))
        check(f"{name}: writes the game's image without a format", image == ("storage image", 0), str(image))


def compute_inputs(position):
    """A compute shader's id for the same pixels"""
    return [np.asarray(position[0]).astype(np.uint32), np.asarray(position[1]).astype(np.uint32), np.uint32(0)]


def run_tonemap_cs(shader, count, constants, textures, position, exposure, settings=None):
    """With the pixel shader's inputs, moved to the compute one's bindings"""
    buffers = {0: constants[2], 1: constants[3]} | ({SETTINGS: settings} if settings else {})
    textures = {slot - 1: texture for slot, texture in textures.items()} | {2: Spirv.Texture(np.full((2, 2, 4), F32(exposure)))}
    output = shader.run(count, buffers, textures, compute_inputs(position))["image"]
    return opaque("tonemap_cs", output) if settings else output[:, :3]


def check_live(shaders, mod, live, step):
    """The captured frame. Returns the tonemap's inputs and the exposure."""
    buffers, textures = load_pass(live, "0xF600527E")
    width, height = textures[5].width, textures[5].height
    x, y, position = grid(width, height, step)
    count = len(x)
    saved = [load_image(live, name, (y, x))[:, :3] for name in ("0xF600527E_rtv1", "0xF600527E_rtv0", "0x49CBC37F_srv2")]
    # The game's three saves of this color are frames apart, and the inputs of others again. Blocks of 8x8 of these pixels where the saves
    # agree have nothing that moves.
    moved = np.maximum(np.abs(saved[1] - saved[0]), np.abs(saved[2] - saved[0])).max(-1)
    block = (y // step // 8) * width + x // step // 8
    _, block = np.unique(block, return_inverse=True)
    largest = np.zeros(block.max() + 1)
    np.maximum.at(largest, block, moved)
    still = largest[block] <= 1 / 32
    saved = saved[0]

    def run(name, exposure, pixels=slice(None), **settings):
        inputs = {**buffers} if name.startswith("game") else {**buffers, SETTINGS: mod.settings(name, **settings)}
        at = [c[pixels] if np.ndim(c) else c for c in position]
        return shaders[name].run(len(at[0]), inputs, textures, at, {2: [F32(exposure), F32(0), F32(0), F32(1)]})

    # The exposure comes from the vertex shader, which isn't captured: the one value that fits the frame
    sample = np.flatnonzero(still & (saved > 0.05).all(-1) & (saved < 0.9).all(-1))[::29]
    low, high = 1 / 64, 64.0
    for _ in range(18):
        middle = (low * high) ** 0.5
        if np.median(run("game_tonemap", middle, sample)[1][:, :3] - saved[sample]) < 0:
            low = middle
        else:
            high = middle
    exposure = (low * high) ** 0.5
    game = run("game_tonemap", exposure)
    difference = (quantize(game[1][:, :3]) - saved)[still]
    error = np.abs(difference).max(-1)
    exact = np.mean(np.abs(difference) <= np.exp2(np.floor(np.log2(np.maximum(saved[still], 1e-4))) - np.array([6, 6, 5])))
    check("the game's tonemap gives its saved output", np.percentile(error, 50) <= 1 / 255 and np.percentile(error, 95) <= 8 / 255 and np.abs(difference.mean()) < 0.5 / 255,
          f"exposure {exposure:.4f}, the {still.mean():.0%} of the frame where nothing moves: code value error median {np.median(error):.5f}, p95 {np.percentile(error, 95):.5f}, bias {difference.mean():+.5f}, "
          f"{exact:.1%} within one step of the format")

    vanilla = run("tonemap", exposure, tonemap=0)
    difference = max(np.abs(vanilla[i][:, :3] - game[i][:, :3]).max() for i in (0, 1))
    check("HDR Tonemap off is the game's output on that frame", difference < 2e-4, f"largest difference {difference:.1e}")

    results = {}
    for name, settings in (("hdr", {}), ("sdr", {"mode": SDR})):
        output = run("tonemap", exposure, **settings)
        check(f"{name}: target 0 stays the game's", np.abs(output[0][:, :3] - game[0][:, :3]).max() < 2e-4)
        results[name] = output[1][:, :3]
    clipped = (game[1][:, :3] >= 1).any(-1)
    light = results["hdr"] ** 2.2 * 203
    check("hdr: the frame is finite, not negative and within the peak", np.isfinite(light).all() and light.min() >= 0 and light.max() <= 1000 * 1.001, f"up to {light.max():.0f} nits")
    check("hdr: what the game clips is above paper white", np.median(light[clipped].max(-1)) > 203, f"{clipped.mean():.2%} of the frame, median {np.median(light[clipped].max(-1)):.0f} nits")
    check("sdr: the frame is within 1 and nothing clips", results["sdr"].max() < 1 and results["sdr"].min() >= 0, f"up to {results['sdr'].max():.4f}, the game {np.mean(game[1][:, :3] >= 1):.2%} at 1")
    medians = [np.median(r) for r in (game[1][:, :3], results["sdr"], results["hdr"])]
    print(f"     frame medians in code values: game {medians[0]:.4f}, sdr {medians[1]:.4f}, hdr {medians[2]:.4f}; mean light {203 * np.mean(game[1][:, :3] ** 2.2):.1f} nits -> hdr {light.mean():.1f}")
    return buffers, textures, exposure


def check_final_live(shaders, mod, live, step):
    buffers, textures = load_pass(live, "0x49CBC37F")
    x, y, position = grid(textures[2].width, textures[2].height, step)
    saved = load_image(live, "0x49CBC37F_rtv0", (y, x))[:, :3]
    game = shaders["game_final"].run(len(x), buffers, textures, position)[0][:, :3]
    other = load_image(live, "0xF600527E_rtv1", (y, x))[:, :3]
    canvas = textures[2].texels[y, x, :3]
    still = (np.abs(other - canvas) <= 1 / 64).all(-1)
    error = np.abs(np.clip(game, 0, 1) - saved).max(-1)[still]
    check("the game's final pass gives its saved output", np.percentile(error, 50) <= 1 / 128 and np.percentile(error, 95) <= 1 / 32, f"code value error median {np.median(error):.5f}, p95 {np.percentile(error, 95):.5f}")
    ours = shaders["final"].run(len(x), {**buffers, SETTINGS: mod.settings("final", tonemap=0)}, textures, position)[0][:, :3]
    low = np.frombuffer(buffers[1], F32).copy()
    sharpening, low[3] = low[3], 1
    game = shaders["game_final"].run(len(x), {**buffers, 1: low.tobytes()}, textures, position)[0][:, :3]
    difference = np.abs(ours - np.clip(game, 0, 1)).max()
    check("HDR Tonemap off is the game's final output on that frame without its Sharpening", difference < 2e-4, f"which was {sharpening:g}, largest difference {difference:.1e}")


def check_branches(shaders, mod, buffers):
    """Every effect of both passes on made up inputs: with HDR Tonemap off they are the game's"""
    random = np.random.default_rng(1)
    count, worst, compute, runs = 4096, [0, 0], [0, 0, 0, 0], 0
    textures = {i: Spirv.Texture(random.random((32, 32, 4), F32) * (4 if i in (5, 6, 7) else 1), (i in (8, 10, 14, 18),) * 2) for i in range(4, 19)}
    position = [np.floor(random.random(count) * 640).astype(F32) + F32(0.5), np.floor(random.random(count) * 360).astype(F32) + F32(0.5), F32(0.5), F32(1)]
    inputs = {2: [F32(1.3), F32(0), F32(0), F32(1)]}
    base = np.frombuffer(buffers[2], F32).reshape(-1, 4).copy()
    base[0], base[1] = [0, 0, 1 / 640, 1 / 360], [0.02, 2, 0.5, 3]
    low = np.frombuffer(buffers[3], F32).reshape(-1, 4).copy()
    low[3:7] = [[900, 0, 0, 0], [0, 900, 0, 0], [0, 0, 900, 0], [0, 0, 0, 1]]
    effects = {
        "none": {}, "power up": {6: [1, .5, .2, .7], 8: [.4] * 4}, "overlay 2": {9: [.3, -.4, .8, 0]}, "overlay 2, whole": {9: [1, 1, .8, 0]}, "overlay 1, bottom": {11: [-.25, .5, .6, 1]},
        "demon vision": {13: [1, 1, 0, 0]}, "demon vision 2": {13: [2, 1, 0, 0]}, "infrared": {14: [1] * 4, 15: [.7] * 4, 16: [10, 20, 30, 1], 17: [900, 500, 2000, 2], 18: [.6] * 4},
        "wave": {13: [1, 1, 0, 0], 14: [1] * 4, 15: [.7] * 4, 16: [10, 20, 30, 1], 17: [900, 500, 2000, 2]}, "augmented": {20: [1] * 4}, "interference": {21: [.5] * 4}, "double vision": {22: [.6] * 4},
        "desaturate": {23: [1] * 4}, "fade": {24: [1, .5, .1, .4]}, "contrast": {3: [1, 0, 1, 1.3]}, "ranges": {3: [3, 0, 1, 1]},
        "grade": {25: [2, -.1, 1, -.5], 26: [.8, .1, .2, 0], 27: [1.2, -.1, -.1, 0], 28: [.1, .2, .3, .01], 29: [.1, .1, .1, .01], 30: [.8, .8, .8, .01]},
    }
    for name, rows in effects.items():
        for mode in (0, 2) if name in ("none", "grade") else (0,):
            high = base.copy()
            for row, value in rows.items():
                high[row] = value
            low[1] = mode
            constants = {2: high.tobytes(), 3: low.tobytes()}
            game = shaders["game_tonemap"].run(count, constants, textures, position, inputs)
            ours = shaders["tonemap"].run(count, {**constants, SETTINGS: mod.settings("tonemap", tonemap=0)}, textures, position, inputs)
            # What the game leaves NaN its target clamps, to 0 or 1 by the driver
            valid = np.isfinite(game[1][:, :3])
            difference = np.abs(np.where(valid, ours[1][:, :3] - game[1][:, :3], 0)).max()
            runs += 1
            if difference > 1e-3 or valid.mean() < 0.9:
                check(f"tonemap, {name}: as the game's", False, f"{difference:.1e}, {valid.mean():.1%} valid")
            worst[0] = max(worst[0], difference)
            hdr = shaders["tonemap"].run(count, {**constants, SETTINGS: mod.settings("tonemap")}, textures, position, inputs)[1][:, :3]
            if not (np.isfinite(hdr).all() and hdr.min() >= 0 and hdr.max() <= (1000 / 203 * 1.001) ** (1 / 2.2)):
                check(f"tonemap, {name}: finite and within the peak in HDR", False, f"{hdr.min()} to {hdr.max()}")
            # The compute versions: against the game's own, then in HDR against the pixel one (the visions' world position is half a pixel off)
            game = run_tonemap_cs(shaders["game_tonemap_cs"], count, constants, textures, position, 1.3)
            ours = run_tonemap_cs(shaders["tonemap_cs"], count, constants, textures, position, 1.3, mod.settings("tonemap_cs", tonemap=0))
            compute[0] = max(compute[0], np.abs(np.where(np.isfinite(game), ours - game, 0)).max())
            ours = run_tonemap_cs(shaders["tonemap_cs"], count, constants, textures, position, 1.3, mod.settings("tonemap_cs"))
            if name in ("infrared", "wave"):
                compute[1] = max(compute[1], 0 if np.isfinite(ours).all() and ours.min() >= 0 and ours.max() <= (1000 / 203 * 1.001) ** (1 / 2.2) else np.inf)
            else:
                compute[1] = max(compute[1], np.abs(ours - hdr).max())
    check("tonemap_cs: each effect as the game's compute shader with HDR Tonemap off", compute[0] < 1e-3, f"largest difference {compute[0]:.1e}")
    check("tonemap_cs: each effect as Luma's pixel shader in HDR", compute[1] < 1e-3, f"largest difference {compute[1]:.1e}")
    check("tonemap: each effect as the game's with HDR Tonemap off, finite and within the peak in HDR", True, f"{runs} runs, largest difference {worst[0]:.1e}")

    ui = random.random((32, 32, 4), F32)
    ui[..., 3] = np.round(ui[..., 3] * 1.6 - 0.3, 1).clip(0, 1)
    ui[..., :3] *= ui[..., 3:]
    textures = {2: Spirv.Texture(random.random((36, 64, 4), F32)), 3: Spirv.Texture(ui)}
    runs, dithers = 0, []
    for mode in (0, 1, 2, 3):
        for gamma, blind, grain, sharpening in ((1, 0, 0, 1), (1.2, 0, 0, 0), (0.8, 1, 0.1, 2), (1, 2, 0, 2), (1, 3, 0, 4)):
            constants, neutral = ({0: np.array([[640, 360, 1 / 640, 1 / 360], [gamma] * 4, [blind, 0, 0, grain]], F32).tobytes(), 1: np.array([[1, 1, 1, value], [mode] * 4, [77, 900, 0, 0]], F32).tobytes()} for value in (sharpening, 1))
            game = np.clip(shaders["game_final"].run(count, neutral, textures, position)[0][:, :3], 0, 1)
            for whites in ({}, {"game": 120.0}):
                ours = shaders["final"].run(count, {**constants, SETTINGS: mod.settings("final", tonemap=0, **whites)}, textures, position)[0][:, :3]
                pixels = slice(None)
                if whites:  # Where there is no UI only the paper white differs, whatever the slider
                    pixels = textures[3].sample(position[0] / 640, position[1] / 360)[:, 3] == 0
                    ours = ours / (120 / 203) ** (1 / 2.2)
                difference = np.abs(ours - game)[pixels].max()
                worst[1] = max(worst[1], difference)
                runs += 1
                if difference > 1e-3:
                    check(f"final, mode {mode}, gamma {gamma}, color blind {blind}, grain {grain}, sharpening {sharpening}, {whites}: as the game's", False, f"{difference:.1e}")
            theirs = np.clip(shaders["game_final_cs"].run(count, neutral, textures, compute_inputs(position))["image"][:, :3], 0, 1)
            ours = opaque("final_cs", shaders["final_cs"].run(count, {**constants, SETTINGS: mod.settings("final_cs", tonemap=0)}, textures, compute_inputs(position))["image"])
            compute[2] = max(compute[2], np.abs(ours - theirs).max())
            pixel = shaders["final"].run(count, {**constants, SETTINGS: mod.settings("final", game=120.0)}, textures, position)[0][:, :3]
            ours = [opaque("final_cs", shaders["final_cs"].run(count, {**constants, SETTINGS: mod.settings("final_cs", game=120.0, dithering=d, PackedCanvas=packed)}, textures, compute_inputs(position))["image"]) for d, packed in ((0, 1), (1, 1), (1, 0))]
            dithered = shaders["final"].run(count, {**constants, SETTINGS: mod.settings("final", game=120.0, dithering=1)}, textures, position)[0][:, :3]
            compute[3] = max(compute[3], np.abs(ours[0] - pixel).max(), np.abs(ours[2] - dithered).max())
            steps = np.exp2(np.floor(np.log2(np.maximum(pixel, 1e-4))) - np.array([6, 6, 5]))
            dithers.append(((ours[1] - ours[0]) / steps)[pixel.min(-1) > 0.01])
    check("final_cs: each mode as the game's compute shader with HDR Tonemap off, without its Sharpening", compute[2] < 1e-3, f"largest difference {compute[2]:.1e}")
    check("final_cs: each mode as Luma's pixel shader in HDR, dithered too for a 16 bit image", compute[3] < 1e-3, f"largest difference {compute[3]:.1e}")
    dithers = np.concatenate(dithers)
    check("final_cs: the dither for an R11G11B10_FLOAT image is within half a step of it, and even", np.abs(dithers).max() < 0.51 and abs(dithers.mean()) < 0.02 and dithers.std() > 0.2, f"up to {np.abs(dithers).max():.2f}, mean {dithers.mean():+.3f}")
    check("final: each mode as the game's with HDR Tonemap off, without its Sharpening, whatever the paper whites", True, f"{runs} runs, largest difference {worst[1]:.1e}")


def check_curve(shaders, mod, buffers):
    def run(colors, name="tonemap", constants={}, by_flares=False, **settings):
        count, inputs, textures, position, exposure = ramp_inputs(buffers, colors, **constants)
        if by_flares:  # The scene is never negative, what is added to it can be
            high = np.frombuffer(inputs[2], F32).reshape(-1, 4).copy()
            high[3, 2] = 1
            inputs[2] = high.tobytes()
            textures[7], textures[5] = textures[5], textures[7]
        if name == "tonemap":
            inputs[SETTINGS] = mod.settings(name, **settings)
        return shaders[name].run(count, inputs, textures, position, exposure)[1][:, :3].astype(np.float64)

    # Without the grade, so gray stays gray: only the curve
    neutral = {"c25": [0] * 4, "c26": [1, 0, 0, 0], "c27": [1, 0, 0, 0], "c28": [0] * 4, "c29": [0] * 4, "c30": [1, 1, 1, 0]}
    scene = np.append(np.geomspace(1e-3, 64, 4000), 6.5e4)
    gray = np.repeat(scene[:, None], 3, 1)
    a, b, _, w = np.frombuffer(buffers[2], F32).reshape(-1, 4)[31].astype(np.float64)
    p, r, scale, _ = np.frombuffer(buffers[2], F32).reshape(-1, 4)[32].astype(np.float64)
    curve = lambda c: scale * ((c * (c * a + p) + r) / (c * (c * a + b) + 0.06) - w)
    fine = np.linspace(0.02, 2, 200001)
    pivot = fine[np.argmax(np.gradient(curve(fine), fine))]
    slope = np.gradient(curve(fine), fine).max()
    print(f"     the curve is steepest at {pivot:.4f}, {curve(pivot):.3f} of white (slope {slope:.3f}), it goes on to {scale * (1 - w):.3f}")
    vanilla = run(gray, constants=neutral, tonemap=0, dithering=0)[:, 1]

    # A peak out of the way shows the grade before the display map
    huge = 1e7
    code = run(gray, constants=neutral, peak=huge)[:, 1]
    expected = np.where(scene <= pivot, curve(scene), curve(pivot) + slope * (scene - pivot))
    error = np.abs(code ** 2.2 / shown(expected) - 1)[(scene > 0.01) & (scene < 65)].max()
    check("hdr: the game's curve to the pivot, its tangent above", error < 5e-3, f"largest relative error {error:.1e}")
    below = scene <= pivot
    dither = np.abs(code - vanilla)[below].max()
    check("hdr: below the pivot the code values are the game's, but for its dither", dither <= 16.5 / 4335, f"largest difference {dither:.5f}, the game's dither adds up to {16 / 4335:.5f}")

    for peak, white in ((400, 203), (1000, 203), (1000, 100), (4000, 203)):
        light = run(gray, constants=neutral, peak=float(peak), game=float(white), ui=float(white))
        nits = mod.nits(light, peak=float(peak), game=float(white), ui=float(white))[:, 1]
        steps = np.diff(nits)
        at_white = nits[np.argmax(vanilla >= 1)]
        middle = np.interp(np.interp(0.18, shown(curve(scene)), scene), scene, nits)
        check(f"hdr, peak {peak}, paper white {white}: gray rises to the peak", steps.min() > -peak * 1e-4 and 0.99 * peak < nits.max() <= peak * 1.001,
              f"game's mid gray {middle:.1f} nits ({0.18 * white:.1f} in the game's), where the game clips {at_white:.0f}, scene 28 at {np.interp(28, scene, nits):.0f}, the format's maximum at {nits.max():.0f}")

    # Hue circles: from dark to far above the clip, every hue keeps moving smoothly
    angles = np.linspace(0, 2 * np.pi, 721)[:-1]
    circle = np.clip(np.stack([np.cos(angles - offset) for offset in (0, 2 * np.pi / 3, 4 * np.pi / 3)], -1) * 0.45 + 0.5, 0.05, 1)
    levels = np.geomspace(0.05, 60, 400)
    colors = (circle[::12, None] * levels[None, :, None]).reshape(-1, 3)
    light = run(colors) ** 2.2
    check("hdr: saturated colors are finite, not negative and within the peak", np.isfinite(light).all() and light.min() >= 0 and light.max() <= 1000 / 203 * 1.001, f"up to {light.max() * 203:.0f} nits")
    # The game's color is its curve's, before the clip: Luma's only differs by one factor for the three channels
    game = shown(curve(colors))
    got = run(colors, constants=neutral) ** 2.2
    error = np.abs(got / got.max(-1, keepdims=True) - game / game.max(-1, keepdims=True)).max()
    check("hdr: the game's hue and saturation from before its clip, at any brightness", error < 2e-3, f"largest difference of the channels' ratios {error:.1e}")
    check("hdr: never darker than the game's clipped light", (got.max(-1) / np.minimum(game, 1).max(-1)).min() > 0.995)
    luminance = (light @ LUMINANCE).reshape(-1, len(levels))
    check("hdr: their relative luminance never falls with the exposure", (np.diff(luminance, axis=1) > -1e-4 * luminance[:, 1:]).all())
    angle, chroma = hue(light)
    turn = np.abs((np.diff(angle.reshape(-1, len(levels)), axis=1) + 180) % 360 - 180)
    seen = chroma.reshape(-1, len(levels))[:, 1:] > 0.02
    check("hdr: no hue breaks along them", turn[seen].max() < 3, f"largest turn {turn[seen].max():.2f} degrees for a step of {levels[1] / levels[0] - 1:.1%} in exposure")
    around = run((circle[:, None] * np.array([0.3, 1, 4, 20])[None, :, None]).reshape(-1, 3)) ** 2.2
    jump = np.abs(np.diff(around.reshape(-1, 4, 3), axis=0)).max((0, 2)) / around.reshape(-1, 4, 3).max((0, 2))
    check("hdr: no breaks around a hue circle", jump.max() < 0.05, f"largest step {jump.max():.1%} of the circle's maximum, for half a degree")

    # Blowout: how much of the shoulder's whitening is left
    levels = np.append(np.geomspace(1e-3, 64, 2000), 6.5e4)
    bright = (levels > 4) & (levels < 65)
    for color in ((1, 0.5, 0.2), (0.2, 0.3, 1), (1, 0.05, 0.05)):
        colors = levels[:, None] * color
        for effect, constants in (("", neutral), (", with the captured grade", {})):
            text = f"hdr, Blowout, {color}{effect}"
            game, half, none = (run(colors, constants=constants, Blowout=blowout) for blowout in (1, 0.5, 0))
            below = levels * max(color) <= pivot
            if constants:  # The grade scales the channels
                check(f"{text}: nothing changes below the pivot", np.abs(none - game)[below].max() < 1e-4)
            # On a display so bright that the display map does nothing there
            light = [(run(colors, constants=constants, peak=huge, Blowout=blowout) ** 2.2 @ LUMINANCE)[(levels > 0.01) & (levels < 4)] for blowout in (1, 0.5, 0)]
            error = max(np.abs(other / light[0] - 1).max() for other in light[1:])
            check(f"{text}: keeps the luminance", error < 0.01, f"off by {error:.2%}")
            lowest = [result.min(1) ** 2.2 / result.max(1) ** 2.2 for result in (game, half, none)]
            check(f"{text}: less of it, more color", (lowest[2] <= lowest[1] + 1e-4)[bright].all() and (lowest[1] <= lowest[0] + 1e-4)[bright].all() and (lowest[2][bright] < lowest[0][bright] - 0.02).all(), "lowest channel at 64 " + ", ".join(f"{value[-2]:.3f}" for value in lowest))
            check(f"{text}: 0 rises without a step, within the peak", np.isfinite(none).all() and none.min() >= 0 and np.diff(none.max(1)).min() > -1e-4 and np.abs(np.diff(none[:-1], axis=0)).max() < 1.5 * np.abs(np.diff(game[:-1], axis=0)).max() + 1e-3 and none.max() <= (1000 / 203 * 1.001) ** (1 / 2.2))
    gray_difference = np.abs(run(gray, constants=neutral, Blowout=0) - run(gray, constants=neutral)).max()
    check("hdr, Blowout: gray stays the same", gray_difference < 1e-4, f"{gray_difference:.1e}")
    for mode in (SDR, SDR_IN_HDR):
        check(f"Blowout does nothing in display mode {mode}", np.array_equal(run(colors, mode=mode, Blowout=0), run(colors, mode=mode)))
    check("Blowout does nothing with the HDR tonemap off", np.array_equal(run(colors, tonemap=0, Blowout=0), run(colors, tonemap=0)))

    # What could go wrong
    odd = np.array([[0, 0, 0], [6.5e4] * 3, [6.5e4, 0, 0], [0, 0, 6.5e4], [1e-7] * 3, [-0.5, 0.2, 0.1], [np.nan, 1, 1], [np.inf, 1, 1]], F32)
    for mode in (SDR, HDR, SDR_IN_HDR):
        for blowout in (1, 0.5, 0) if mode == HDR else (1,):
            output = run(odd, mode=mode, Blowout=blowout)
            limit = (1000 / 203 * 1.002) ** (1 / 2.2) if mode == HDR else 1  # The rolloff loses its anchor in the float's rounding in light above 1e5
            check(f"black, the format's maximum, negative, infinite and NaN inputs, display mode {mode}, Blowout {blowout}", np.isfinite(output).all() and output.min() >= 0 and output.max() <= limit and output[0].max() < 1e-3, f"{output.min():.4f} to {output.max():.4f}")

    # Negative colors (from the fades, overlays and grade offsets), across the curve's poles at about -0.3 and -0.6
    levels = np.linspace(-1, 1, 41)
    negative = np.stack(np.meshgrid(levels, levels, [-0.4, 0.0, 0.3], indexing="ij"), -1).reshape(-1, 3).astype(F32)
    game = run(negative, "game_tonemap", by_flares=True)
    error = np.abs(run(negative, by_flares=True, tonemap=0) - game).max()
    check("negative colors: as the game's with the HDR tonemap off", error < 1e-5, f"{error:.1e}")
    scene_error = np.abs(run(negative, tonemap=0) - run(np.maximum(negative, 0), "game_tonemap")).max()
    check("a negative scene: as the game's with 0, which its R11G11B10_FLOAT gave", scene_error < 1e-5, f"{scene_error:.1e}")
    output = run(negative, by_flares=True, peak=huge)  # Without the display map
    black = output[game <= 16.5 / 4335].max()
    check("hdr: what is black in the game is in Luma's grade, negative colors included, but for the dither", black <= 16.5 / 4335, f"{black:.4f}")

    # Constants without a toe: the pivot can't be below mid gray, nor broken
    for name, rows in (("without a toe", {"c32": [0.3, 0.005, 1.6, 0]}), ("a straight one", {"c31": [0, 0.3, 0.025, 0.0833]})):
        output = run(gray, constants={**neutral, **rows})
        check(f"hdr: a curve {name} still rises and is finite", np.isfinite(output).all() and np.diff(output[:, 1]).min() > -1e-4)

    # SDR
    sdr = run(gray, constants=neutral, mode=SDR)[:, 1]
    game_light, sdr_light = shown(curve(scene)), sdr ** 2.2
    low = game_light < 0.79
    error = np.abs(sdr_light - game_light)[low].max()
    check("sdr: the game's light up to 0.8 of white, then below 1", error < 2e-3 and sdr.max() < 1 and np.diff(sdr).min() >= -1e-6, f"largest difference {error:.1e}, the game's white at {np.interp(1, game_light, sdr_light):.3f}, top {sdr_light.max():.4f}")
    same = np.abs(run(gray, constants=neutral, mode=SDR_IN_HDR)[:, 1] - sdr).max()
    check("sdr in hdr: as sdr", same < 1e-5)

    # The dither, on the format the canvas keeps
    flat = np.full((4096, 3), 0.0) + np.linspace(1.5, 3, 256).repeat(16)[:, None]
    count, inputs, textures, position, exposure = ramp_inputs(buffers, flat, **neutral)
    position = [np.tile(np.arange(4), 1024).astype(F32) + F32(0.5) + np.arange(4096).astype(F32) // 16 * 16, np.tile(np.arange(4).repeat(4), 256).astype(F32) + F32(0.5), F32(0.5), F32(1)]
    outputs = {}
    for dithering in (0, 1):
        inputs[SETTINGS] = mod.settings("tonemap", dithering=dithering, PackedCanvas=1)
        outputs[dithering] = shaders["tonemap"].run(count, inputs, textures, position, exposure)[1][:, :3].astype(np.float64)
    truth = (outputs[0] ** 2.2).reshape(-1, 16, 3).mean(1)
    plain, dithered = ((quantize(outputs[i]) ** 2.2).reshape(-1, 16, 3).mean(1) / truth - 1 for i in (0, 1))
    inputs[SETTINGS] = mod.settings("tonemap", dithering=1)
    check("hdr: no dither for a 16 bit canvas", np.array_equal(shaders["tonemap"].run(count, inputs, textures, position, exposure)[1][:, :3], outputs[0].astype(F32)))
    check("hdr: the dither hides the canvas format's steps", np.abs(dithered).max() < np.abs(plain).max() / 4, f"worst error of a 4x4 block's light, red/green {np.abs(plain[:, :2]).max():.2%} -> {np.abs(dithered[:, :2]).max():.2%}, blue {np.abs(plain[:, 2]).max():.2%} -> {np.abs(dithered[:, 2]).max():.2%}")


def check_whites(shaders, mod):
    """The final pass and Luma's composition: each white in nits"""
    canvas = np.zeros((1, 4, 4), F32)
    canvas[0, :, :3] = np.array([[1.0], [0.5], [(1000 / 203) ** (1 / 2.2)], [1.0]])
    ui = np.zeros((1, 4, 4), F32)
    ui[0, 3] = 1  # White UI over the last pixel
    textures = {2: Spirv.Texture(canvas), 3: Spirv.Texture(ui)}
    constants = lambda gamma=1: {0: np.array([[4, 1, 0.25, 1], [gamma] * 4, [0] * 4], F32).tobytes(), 1: np.array([[1, 1, 1, 1], [0] * 4, [0] * 4], F32).tobytes()}
    position = [np.arange(4, dtype=F32) + F32(0.5), F32(0.5), F32(0.5), F32(1)]

    def nits(gamma=1, **settings):
        output = shaders["final"].run(4, {**constants(gamma), SETTINGS: mod.settings("final", **settings)}, textures, position)[0][:, :3]
        return mod.nits(output, **settings)[:, 1]

    for game, interface in ((203.0, 203.0), (120.0, 203.0), (300.0, 100.0)):
        got = nits(game=game, ui=interface, peak=2000.0)
        expected = [game, 0.5 ** 2.2 * game, 1000 / 203 * game, interface]
        check(f"paper white {game:.0f}, UI {interface:.0f}: in nits", np.allclose(got, expected, rtol=2e-3), ", ".join(f"{value:.1f}" for value in got) + " for scene white, half code, a highlight and the UI")
    got = nits(gamma=1.3, game=120.0, ui=203.0, peak=2000.0)
    check("the brightness slider moves neither white nor a highlight", np.allclose(got[[0, 2, 3]], [120, 1000 / 203 * 120, 203], rtol=2e-3) and np.isclose(got[1], 0.5 ** (1.3 * 2.2) * 120, rtol=2e-3), ", ".join(f"{value:.1f}" for value in got))
    got = nits(mode=SDR)
    check("sdr: white is the display's", np.allclose(got[[0, 3]], 80, rtol=2e-3) and got.max() <= 80.01, ", ".join(f"{value:.1f}" for value in got))
    got = nits(dithering=1)
    check("the output dither stays small", abs(got[0] / 203 - 1) < 0.02 and got.min() >= 0, f"white at {got[0]:.1f}")


def check_last_image_ui(shaders, mod):
    """The UI that shows the last image: the game's with one paper white, and as bright as the scene around it with two"""
    random = np.random.default_rng(8)
    count = 2048
    pixel = [np.floor(random.random(count) * 64).astype(F32) + F32(0.5), np.floor(random.random(count) * 36).astype(F32) + F32(0.5), F32(0.5), F32(1)]
    uv = [pixel[0] / 64, pixel[1] / 36]
    inputs = {0: [F32(0.9), F32(0.8), F32(0.7), F32(0.95)], 2: [*uv, *uv], 3: [*uv, *uv], 4: [*uv, F32(0.9), F32(0)]}
    for name, (_, image, others) in LAST_IMAGE_UI.items():
        game, ours = shaders["game_" + name], shaders[name]
        theirs, mine = game.bindings(), ours.bindings()
        # Whatever the compilers left of them: the blurs' second texture has a weight of 0
        same = mine.pop(SETTINGS, None) is not None and all(theirs.get(slot) == kind for slot, kind in mine.items()) and ours.locations(1) == game.locations(1)
        textures = {slot: Spirv.Texture(random.random((36, 64, 4), F32)) for slot in (3, 4, 5)}
        textures[image] = Spirv.Texture(random.random((36, 64, 4), F32) * F32(1.5))
        largest, scales = 0, []
        for mode in range(1 if name == "UIMagnifier" else 5):
            for scale in (1, 0.5):
                buffers = {1: np.array([[0, 0, 1 / 64, 1 / 36], [mode] * 4], F32).tobytes(), 2: np.array([scale] * 4, F32).tobytes()}
                expected = game.run(count, buffers, textures, pixel, inputs)[0]
                draw = lambda **settings: ours.run(count, {**buffers, SETTINGS: mod.settings(name, **settings)}, textures, pixel, inputs)[0]
                for settings in ({}, {"mode": SDR}, {"tonemap": 0}):
                    largest = np.maximum(largest, np.abs(draw(**settings) - expected).max())
                for white, interface in ((120.0, 203.0), (300.0, 100.0)):
                    output = draw(game=white, ui=interface)
                    largest = np.maximum(largest, np.abs(output[:, 3] - expected[:, 3]).max())
                    lit = expected[:, :3] > 1 / 64
                    # In nits, of the UI's white and of the scene's
                    scales.append(np.abs((output[:, :3][lit] ** 2.2 * interface) / (expected[:, :3][lit] ** 2.2 * white) - 1).max())
        check(f"{name}: the game's bindings and inputs, and its output with one paper white", same and np.isfinite(largest) and largest < 1e-4, f"largest difference {largest:.1e}")
        check(f"{name}: the scene's brightness when the UI's white is another", max(scales) < 5e-3, f"largest error {max(scales):.2%}")


def check_outlines(shaders):
    """The game's at 100%, and at 50% the same on screen as at 100%"""
    random = np.random.default_rng(12)
    width, height, count = 384, 216, 6000
    pixel = [np.floor(random.random(count) * c / 2).astype(F32) + F32(0.5) for c in (width, height)] + [F32(0.1), F32(1)]
    on_screen = [pixel[0] * 2, pixel[1] * 2, *pixel[2:]]
    y, x = np.mgrid[0:64, 0:64]
    for name, (_, mask, depth) in OUTLINES.items():
        game, ours = shaders["game_" + name], shaders[name]
        theirs, mine = game.bindings(), ours.bindings()
        same = all(theirs.get(slot) == kind for slot, kind in mine.items()) and ours.locations(1) == game.locations(1)
        at_full, at_half, vanilla, drawn = [], [], [], []
        for run in range(12):
            shape = np.hypot(x - 32, y - 32) < 12 + run
            texels = np.where(shape[..., None], random.random(4) * [0.6, 1, 1, 1] + [0.2, 0, 0, 0], 0)
            textures = {slot: Spirv.Texture(random.random((16, 16, 4)), (True, True)) for slot in (2, 3, 4, 5)}
            textures[mask] = Spirv.Texture(texels)
            if depth:
                textures[depth] = Spirv.Texture(np.full((1, 1, 4), random.uniform(0.3, 1)))
            rest = random.random((8, 4)) + 0.2
            rest[0] = [random.uniform(0, 5000), 100, 0, 0]
            rest[1] = random.uniform(1, 4)
            if name == "OutlineSobel":
                rest[0] = 0.05
            low = np.array([[random.random() * (run % 2)] * 4], F32).tobytes()

            def draw(shader, position, scale):
                scene = [0, 0, 1 / (width * scale), 1 / (height * scale)]
                buffers = {0: np.array([scene, [0, 0, 1 / width, 1 / height], *rest], F32).tobytes(), 1: low}
                output = shader.run(count, buffers, textures, position)[0]
                return np.where(shader.discarded[:, None], F32(0), output)

            expected = draw(game, on_screen, 1)
            differs = lambda output: (np.abs(output - expected) > 2e-3 * (1 + np.abs(expected))).any(1).mean()
            drawn.append((expected != 0).any(1).mean())
            at_full.append(differs(draw(ours, on_screen, 1)))
            at_half.append(differs(draw(ours, pixel, 0.5)))
            vanilla.append(differs(draw(game, pixel, 0.5)))
        # A mask's edge is a step: the coordinates' last bits can take a pixel to its other side
        check(f"{name}: the game's bindings, its output at 100%, and the same on screen at 50%", same and max(drawn) > 0.02 and max(at_full) < 2e-3 and max(at_half) < 5e-3 and max(vanilla) > 0.01,
              f"pixels drawn {max(drawn):.1%}, that differ {max(at_full):.2%}, at 50% {max(at_half):.2%} (the game's own {max(vanilla):.1%})")


    # What the scene's R11G11B10_FLOAT didn't keep of them
    for name, (_, mask, depth) in OUTLINES.items():
        textures = {slot: Spirv.Texture(np.random.default_rng(slot).random((16, 16, 4)), (True, True)) for slot in (2, 3, 4, 5)}
        textures[mask] = Spirv.Texture(random.random((64, 64, 4)))
        if depth:
            textures[depth] = Spirv.Texture(np.ones((1, 1, 4)))
        valid, drawn = True, 0
        for bad in (-3.0, np.nan, np.inf, 1e6):
            rows = np.tile(np.array([bad, 0.5, bad, 0.5], F32), (8, 1))
            rows[0] = [0.05, 0.05, 0.05, 0.05] if name == "OutlineSobel" else [100, 1000, 0, 0]
            rows[1] = rows[1] if name == "OutlineSobel" else 2
            buffers = {0: np.array([[0, 0, 1 / width, 1 / height], [0, 0, 1 / width, 1 / height], *rows], F32).tobytes(), 1: bytes(16)}
            shader = shaders[name]
            output = shader.run(count, buffers, textures, on_screen)[0][~shader.discarded]
            valid &= np.isfinite(output).all() and (output >= 0).all() and (output <= 65024).all()
            drawn += len(output)
        check(f"{name}: no negative, NaN or infinite value for the 16 bit scene", valid and drawn > 0, f"{drawn} pixels")


def check_copy(shaders):
    """The color as it is. Alpha 1 for an image that is R11G11B10_FLOAT in the game, whatever it has, else the image's."""
    shader = shaders["Copy"]
    source = np.random.default_rng(15).random((8, 8, 4), F32) * 4
    y, x = (axis.ravel() for axis in np.mgrid[0:8, 0:8])
    position = [x.astype(F32) + F32(0.5), y.astype(F32) + F32(0.5), F32(0.5), F32(1)]
    marked, unmarked = (shader.run(64, {0: np.array([[0, 0, 1 / 8, 1 / 8], [has_none, 0, 0, 0]], F32).tobytes()}, {1: Spirv.Texture(source)}, position)[0] for has_none in (1, 0))
    source = source.reshape(-1, 4)
    check("Copy: the image's color, and alpha 1 where the game's image has none", np.allclose(marked[:, :3], source[:, :3], rtol=1e-5) and (marked[:, 3] == 1).all() and set(shader.bindings()) == {(0, 0), (0, 1)}, str(sorted(shader.bindings())))
    check("Copy: another image as it is", np.allclose(unmarked, source, rtol=1e-5))


def check_video(shaders, mod):
    """A video in full range: ours is the game's of the same video in limited range, on the swapchain then with AutoHDR"""
    game, ours = shaders["game_Video"], shaders["Video"]
    theirs, mine = game.bindings(), ours.bindings()
    settings = mine.pop(SETTINGS, None)
    check("Video: the game's bindings and inputs, and Luma's settings in set 7", theirs == mine and settings is not None and ours.locations(1) == game.locations(1), f"{len(mine)} + 1")
    random = np.random.default_rng(9)
    count = 4096
    pixel = [F32(0.5), F32(0.5), F32(0.5), F32(1)]
    uv = [random.random(count, F32) * F32(1.5) - F32(0.25), random.random(count, F32) * F32(1.5) - F32(0.25)]
    planes = {slot: Spirv.Texture(np.repeat(np.round(random.random((36, 64, 1)) * 255).astype(F32) / F32(255), 4, -1), (slot == 5,) * 2) for slot in (2, 3, 4, 5)}

    def draw(shader, planes, at, tint, has_alpha=0.0, scale=1.0, fullscreen=True, in_limited=False, **values):
        buffers = {1: np.array([[has_alpha, has_alpha if fullscreen else -2 if in_limited else -1, 0, 0], [scale] * 4], F32).tobytes()} | ({} if shader is game else {SETTINGS: mod.settings("Video", **values)})
        return shader.run(count, buffers, planes, pixel, {0: [F32(value) for value in tint], 2: [*at, F32(0), F32(0)]})[0]

    # The same picture in limited range, which the game's shader decodes right
    limited = {slot: Spirv.Texture(planes[slot].texels * F32(span / 255) + F32(low / 255), (False, False)) for slot, span, low in ((2, 219, 16), (3, 224, 128 - 128 * 224 / 255), (4, 224, 128 - 128 * 224 / 255))} | {5: planes[5]}
    largest = 0
    for tint, has_alpha, scale in (((1, 1, 1, 1), 0, 1), ((0.8, 0.6, 0.9, 0.7), 1, 1), ((1, 1, 1, 1), 1, 1.5)):
        expected = np.clip(draw(game, limited, uv, tint, has_alpha, scale), 0, 1)
        for values in ({}, {"mode": SDR}, {"mode": SDR, "VideoAutoHDREnable": 1}, {"VideoAutoHDREnable": 1, "VideoAutoHDRBoost": 0}):
            largest = max(largest, np.abs(draw(ours, planes, uv, tint, has_alpha, scale, **values) - expected).max())
    check("Video: full range decodes as the game's shader does limited, without AutoHDR, in SDR and with no boost", largest < 7e-3, f"largest difference {largest:.1e}")
    # In the UI and the world. The game doesn't clamp the decoded color, which only matters where the range is wrong.
    largest, range_error, lowest, highest = 0, 0, 0, 0
    for tint, has_alpha, scale in (((1, 1, 1, 1), 0, 1), ((0.8, 0.6, 0.9, 0.7), 1, 1), ((1, 1, 1, 0.5), 1, 0.7)):
        expected = np.clip(draw(game, limited, uv, tint, has_alpha, scale), 0, (*(F32(value * scale) for value in tint[:3]), 1))
        output = draw(ours, planes, uv, tint, has_alpha, scale, fullscreen=False, VideoAutoHDREnable=1, VideoAutoHDRBoost=1, game=80.0)
        largest = max(largest, np.abs(output - expected).max())
        in_game = draw(game, planes, uv, tint, has_alpha, scale)
        output = draw(ours, planes, uv, tint, has_alpha, scale, fullscreen=False, in_limited=True, VideoAutoHDREnable=1)
        range_error = max(range_error, np.abs(output - np.maximum(in_game, 0)).max())
        lowest, highest = min(lowest, in_game.min()), max(highest, output.max())
    check("Video: not fullscreen, the same with neither AutoHDR nor a paper white", largest < 7e-3, f"largest difference {largest:.1e}")
    check("Video: in limited range, the game's own without its negative values", range_error < 1e-5 and lowest < -0.1 and highest > 1.05, f"largest difference {range_error:.1e}, the game's from {lowest:.2f}, ours to {highest:.2f}")
    for name, constants, limit in (("VideoAdditive", (0.7, 0, 0, 0), (0.35,) * 3), ("VideoColorBlend", (0.4, 1.5, 0.8, 0.6), (0.24, 0.6, 0.48))):
        game_blend, blend = shaders["game_" + name], shaders[name]
        check(f"{name}: the game's bindings and inputs", blend.bindings() == game_blend.bindings() and blend.locations(1) == game_blend.locations(1))
        inputs = {0: [F32(0.3), F32(0.6), F32(0.9), F32(0.5)], 2: [*uv, F32(0), F32(0)]}
        inputs = {location: value for location, value in inputs.items() if location in game_blend.locations(1)}
        run = lambda shader, source, values=constants: shader.run(count, {1: np.array(values, F32).tobytes()}, source, pixel, inputs)[0]
        expected, output = np.clip(run(game_blend, limited)[:, :3], 0, np.array(limit, F32)), run(blend, planes)
        largest = np.abs(output[:, :3] - expected).max()
        check(f"{name}: full range decodes as the game's shader does limited", largest < 7e-3 and not output[:, 3].any() and output[:, :3].max() > 0.2, f"largest difference {largest:.1e}")
        marked = (*constants[:3], -1) if name == "VideoAdditive" else (constants[0], 65536, *constants[2:])  # As Main.cpp, and CanvasCheck.cpp's MarkLimitedRange
        in_game, output = run(game_blend, planes), run(blend, planes, marked)
        check(f"{name}: the game's shader ignores the mark of the limited range", np.array_equal(in_game, run(game_blend, planes, marked)))
        error = np.abs(output - np.maximum(in_game, 0)).max()
        check(f"{name}: in limited range, the game's own without its negative values", error < 1e-5 and in_game.min() < -0.05, f"largest difference {error:.1e}, the game's from {in_game.min():.2f}")

    # Grays, from black to white
    codes = np.linspace(0, 1, count, dtype=F32)
    ramp = {2: Spirv.Texture(np.repeat(codes[None, :, None], 4, -1)), **{slot: Spirv.Texture(np.full((1, 1, 4), F32(128 / 255))) for slot in (3, 4, 5)}}
    at = [(np.arange(count, dtype=F32) + F32(0.5)) / F32(count), F32(0.5)]
    for white, interface, peak in ((80.0, 80.0, 450.0), (120.0, 203.0, 450.0), (203.0, 203.0, 1000.0), (203.0, 203.0, 300.0)):
        values = {"game": white, "ui": interface, "peak": peak}
        off, on = (mod.nits(draw(ours, ramp, at, (1, 1, 1, 1), VideoAutoHDREnable=enable, **values)[:, :3], **values)[:, 1] for enable in (0, 1))
        expected = min(white * (80 + (250 - 80) * 0.5) / 80, peak)
        dark = (off > white * 0.01) & (off < white * 0.18)
        check(f"Video, paper white {white:.0f}, UI {interface:.0f}, peak {peak:.0f}: AutoHDR's white, a rising ramp, and midtones and shadows nearly as they were",
              abs(off[-1] / white - 1) < 0.02 and abs(on[-1] / expected - 1) < 0.03 and np.diff(on).min() > -1e-2 and np.abs(on[dark] / off[dark] - 1).max() < 0.07,
              f"white {off[-1]:.0f} -> {on[-1]:.0f} nits, {expected:.0f} expected; up to 18% of white {np.abs(on[dark] / off[dark] - 1).max():.1%} brighter")


def check_hudless(shaders, mod):
    """The image without the UI, for frame generation: the presented one to the bit wherever there is no UI"""
    random = np.random.default_rng(4)
    count, runs = 4096, 0
    ui = np.zeros((32, 32, 4), F32)
    ui[8:20, 8:20, 3] = 0.6
    ui[8:20, 8:20, :3] = random.random((12, 12, 3), F32) * 0.6
    canvas = Spirv.Texture(random.random((36, 64, 4), F32) * 1.8)
    x, y = np.floor(random.random(count) * 640).astype(F32), np.floor(random.random(count) * 360).astype(F32)
    position = [x + F32(0.5), y + F32(0.5), F32(0.5), F32(1)]
    without_ui = (Spirv.Texture(ui).sample(position[0] / 640, position[1] / 360) == 0).all(-1)
    same, covers, equal = True, True, True
    for mode in (0, 1, 2, 3):
        for gamma, blind, grain, sharpening in ((1, 0, 0.1, 1), (1.2, 0, 0, 0), (0.8, 1, 0.1, 1), (1, 3, 0.1, 1)):
            high = np.array([[640, 360, 1 / 640, 1 / 360], [gamma] * 4, [blind, 0, 0, grain]], F32).tobytes()
            low = np.array([[1, 1, 1, sharpening], [mode] * 4, [77, 900, 0, 0]], F32).tobytes()
            for settings in ({"mode": HDR, "game": 120.0, "dithering": 1}, {"mode": HDR, "game": 300.0, "ui": 100.0}, {"mode": SDR, "dithering": 1}, {"mode": SDR, "tonemap": 0}, {"mode": SDR_IN_HDR, "game": 120.0, "dithering": 1}):
                for stage in ("", "_cs"):
                    inputs = compute_inputs(position) if stage else position
                    image = lambda output: opaque("luma_final or final" + stage, output["image"]) if stage else output[0][:, :3]
                    presented = image(shaders["final" + stage].run(count, {0: high, 1: low, SETTINGS: mod.settings("final" + stage, **settings)}, {2: canvas, 3: Spirv.Texture(ui)}, inputs))
                    # As Main.cpp draws it: the two buffers as one, and no texture for the UI, which reads zero
                    hudless = image(shaders["luma_final" + stage].run(count, {CBUFFER: high + low, SETTINGS: mod.settings("luma_final" + stage, **settings)}, {2: canvas, 3: Spirv.Texture(np.zeros((1, 1, 4), F32))}, inputs))
                    # The presented image is this shader's too when it reads Luma's canvas
                    luma = image(shaders["luma_final" + stage].run(count, {CBUFFER: high + low, SETTINGS: mod.settings("luma_final" + stage, **settings)}, {2: canvas, 3: Spirv.Texture(ui)}, inputs))
                    equal &= np.array_equal(presented, luma)
                    same &= np.array_equal(presented[without_ui], hudless[without_ui])
                    covers &= np.mean((presented != hudless).any(-1)[~without_ui]) > 0.9
                    runs += 1
    check("hudless: the presented image to the bit where there is no UI, grain and dither included, as a pixel and a compute shader", same and 0.5 < without_ui.mean() < 0.95, f"{runs} runs, {without_ui.mean():.0%} of the pixels")
    check("hudless: another image where there is UI", covers)
    check("luma_final: the final pass drawn by Luma is the game's replaced one to the bit, UI included", equal)


# ---- The 16 bit canvas ----

def run_luma_tonemap(shaders, mod, count, constants, textures, position, exposure, stage="", **settings):
    """As Main.cpp draws it: the 16 bit canvas, the game's target 1, and its target 0 (not in the compute one). The exposure is the texture's 2
    times the vertex shader's factor. Every texture clamps, as Luma's sampler does."""
    name = "luma_tonemap" + stage
    row = np.array([1 if stage else exposure / 2, 0, 0, 0], F32).tobytes()
    buffers = {CBUFFER: constants[2] + constants[3] + row, SETTINGS: mod.settings(name, **settings)}
    sources = {slot: Spirv.Texture(textures[slot].texels) for slot in range(4, 10)} | {2: Spirv.Texture(np.full((2, 2, 4), F32(exposure if stage else 2)))}
    if stage:
        output = shaders[name].run(count, buffers, sources, compute_inputs(position))
        return opaque(name, output["image", UAV]), opaque(name, output["image", UAV + 1]), None
    output = shaders[name].run(count, buffers, sources, position)
    canvas = opaque(name, output[0])
    # The second pass reads the canvas' texel at its own pixel
    at = PerPixel(canvas.astype(np.float16).astype(F32))
    return canvas, opaque("luma_dither", shaders["luma_dither"].run(count, {SETTINGS: mod.settings("luma_dither", **settings)}, {0: at}, position)[0]), opaque(name, output[1])


class PerPixel:
    """A texture that gives each pixel its own texel"""

    def __init__(self, colors):
        self.colors = np.concatenate([colors, np.ones((len(colors), 1), F32)], -1)

    def fetch(self, _x, _y):
        return self.colors


# In effects that Luma's pass draws, by rows of cb 2, and those it leaves to the game (Doom::CanDrawTonemap)
DRAWN = {"none": {}, "double vision": {22: [.6] * 4}, "desaturate": {23: [1] * 4}, "fade": {24: [1, .5, .1, .4]}, "contrast": {3: [1, 0, 1, 1.3]}, "ranges": {3: [3, 0, 1, 1]},
         "grade": {25: [2, -.1, 1, -.5], 26: [.8, .1, .2, 0], 27: [1.2, -.1, -.1, 0], 28: [.1, .2, .3, .01], 29: [.1, .1, .1, .01], 30: [.8, .8, .8, .01]}}
LEFT = {"power up": {6: [1, .5, .2, .7], 8: [.4] * 4}, "overlay 2": {9: [1, 1, .8, 0]}, "overlay 1": {11: [1, 1, .8, 0]}, "demon vision": {13: [1, 1, 0, 0]}, "infrared": {14: [1] * 4, 15: [.7] * 4, 16: [10, 20, 30, 1], 17: [900, 500, 2000, 2], 18: [.6] * 4},
        "augmented": {20: [1] * 4}, "interference": {21: [.5] * 4}}


def check_canvas_passes(shaders, mod, buffers, live, step):
    """The tonemap drawn by Luma against the game's one with Luma's shader, which it replaces"""
    random = np.random.default_rng(6)
    count = 4096
    textures = {i: Spirv.Texture(random.random((32, 32, 4), F32) * (4 if i in (5, 6, 7) else 1), (i in (8, 10, 14, 18),) * 2) for i in range(4, 19)}
    position = [np.floor(random.random(count) * 640).astype(F32) + F32(0.5), np.floor(random.random(count) * 360).astype(F32) + F32(0.5), F32(0.5), F32(1)]
    base = np.frombuffer(buffers[2], F32).reshape(-1, 4).copy()
    base[0], base[1], base[4] = [0, 0, 1 / 640, 1 / 360], [0.02, 2, 0.5, 3], [0.9, 0.1, 0.5625, 0.5]
    low = np.frombuffer(buffers[3], F32).reshape(-1, 4).copy()
    worst, steps, flips, compute, compute_flips, left = 0, 0, [], [0, 0], [], []

    def compare(constants, textures, position, count, exposure, **settings):
        replaced = {d: shaders["tonemap"].run(count, {**constants, SETTINGS: mod.settings("tonemap", dithering=d, PackedCanvas=1, **settings)}, textures, position, {2: [F32(exposure), F32(0), F32(0), F32(1)]}) for d in (0, 1)}
        canvas, target, vanilla = run_luma_tonemap(shaders, mod, count, constants, textures, position, exposure, dithering=1, PackedCanvas=1, **settings)
        difference = max(np.abs(canvas - replaced[0][1][:, :3]).max(), np.abs(vanilla - replaced[0][0][:, :3]).max())
        theirs = replaced[1][1][:, :3]
        size = np.exp2(np.floor(np.log2(np.maximum(theirs, 2.0 ** -14))) - np.array([6, 6, 5]))
        apart = np.abs(quantize(target) - quantize(theirs)) / size
        return difference, apart

    for name, rows in (DRAWN | LEFT).items():
        for mode in (0, 2) if name == "none" else (0,):
            for scale in (1.0, 0.7) if name in ("none", "double vision") else (1.0,):
                high = base.copy()
                for row, value in rows.items():
                    high[row] = value
                low[0], low[1] = [scale, scale, 1 / scale, 1 / scale], mode
                constants = {2: high.tobytes(), 3: low.tobytes()}
                difference, apart = compare(constants, textures, position, count, 0.1 if name in LEFT else 1.3)
                if name in LEFT:
                    left.append((name, difference))
                    continue
                worst, steps = max(worst, difference), max(steps, apart.max())
                if name != "ranges":  # A debug view, dithered now
                    flips.append(np.mean(apart > 0))
                canvas, target, _ = run_luma_tonemap(shaders, mod, count, constants, textures, position, 1.3, dithering=1, PackedCanvas=1)
                ours = run_luma_tonemap(shaders, mod, count, constants, textures, position, 1.3, "_cs", dithering=1, PackedCanvas=1)
                compute[0] = max(compute[0], np.abs(ours[0] - canvas).max())
                compute[1] = max(compute[1], (np.abs(quantize(ours[1]) - quantize(target)) / np.exp2(np.floor(np.log2(np.maximum(target, 2.0 ** -14))) - np.array([6, 6, 5]))).max())
                compute_flips.append(np.mean(quantize(ours[1]) != quantize(target)))
    check("luma_tonemap: the canvas and the game's target 0 are the replaced shader's, in each effect that Luma draws", worst < 2e-3, f"largest difference {worst:.1e} (the lens dirt is filtered by hand)")
    check("luma_tonemap: the game's target 1 is the replaced shader's, but for a step of its format where the 16 bit one rounds", steps <= 2.01 and max(flips) < 0.05, f"{max(flips):.1%} of the values, up to {steps:.0f}")
    check("luma_tonemap_cs: the canvas and the game's image as the pixel passes'", compute[0] < 1e-4 and compute[1] <= 2.01 and max(compute_flips) < 0.05, f"largest difference {compute[0]:.1e}, {max(compute_flips):.1%} of the image's values a step apart")
    check("luma_tonemap: every effect it leaves out would show, so the game has to draw it", min(difference for _, difference in left) > 0.01, ", ".join(f"{name} {difference:.2f}" for name, difference in left))

    captured, frame = load_pass(live, "0xF600527E")
    x, _, position = grid(frame[5].width, frame[5].height, step)
    for name, settings in (("hdr", {}), ("sdr", {"mode": SDR})):
        difference, apart = compare(captured, frame, position, len(x), 1.0, **settings)
        check(f"luma_tonemap, {name}: the captured frame as the replaced shader's", difference < 2e-3 and apart.max() <= 2.01, f"largest difference {difference:.1e}, target 1 differs in {np.mean(apart > 0):.2%} of the values")


def check_banding(shaders, mod, buffers):
    """Slow ramps through the tonemap, the canvas in either format, the final pass and Luma's composition, to the display's code values: 10 bit
    PQ in HDR, 8 bit in SDR. "error": of the mean over 8x8 pixels, which the eye sees as bands. "noise": of a pixel around it."""
    width, height = 1024, 8
    rows = {25: [0] * 4, 26: [1, 0, 0, 0], 27: [1, 0, 0, 0], 28: [0] * 4, 29: [0] * 4, 30: [1, 1, 1, 0]}
    x = np.tile(np.arange(width), height)
    y = np.repeat(np.arange(height), width)
    position = [x.astype(F32) + F32(0.5), y.astype(F32) + F32(0.5), F32(0.5), F32(1)]
    results = {}
    tints = {"neutral": [1, 1, 1], "sky blue": [0.35, 0.6, 1.0], "red": [1.0, 0.12, 0.08], "blue": [0.1, 0.15, 1.0]}
    print("     canvas -> display, errors in its code values: bands (mean of 8x8) p95 / largest, noise of a pixel (standard deviation)")
    for mode, scale, dark in ((HDR, 1023, 0.02), (SDR, 255, 0.02)):
        for tint, color in tints.items():
            for level, (start, end) in {"dark": (dark, dark * 1.5), "middle": (0.3, 0.45), "bright": (1.5, 2.5)}.items():
                ramp = np.linspace(start, end, width)[:, None] * np.array(color)
                scene = np.ones((1, width, 4), F32)
                scene[0, :, :3] = ramp
                high = np.frombuffer(buffers[2], F32).reshape(-1, 4).copy()
                high[0], high[1], high[4] = [0, 0, 1 / width, 1 / height], [0, 1, 0, 5], [1, 0, 0.5625, 0]
                for row, value in rows.items():
                    high[row] = value
                textures = {i: Spirv.Texture(np.zeros((1, 1, 4), F32)) for i in range(4, 19)} | {4: Spirv.Texture(np.full((1, 1, 4), F32(127 / 255))), 5: Spirv.Texture(scene)}
                constants = {2: high.tobytes(), 3: buffers[3]}

                def display(canvas, stage="", **settings):
                    image = np.ones((height, width, 4), F32)
                    image[..., :3] = canvas.reshape(height, width, 3)
                    final = np.array([[width, height, 1 / width, 1 / height], [1] * 4, [0] * 4, [1] * 4, [0] * 4, [0] * 4], F32).tobytes()
                    name = "luma_final" + stage
                    output = shaders[name].run(len(x), {CBUFFER: final, SETTINGS: mod.settings(name, mode=mode, **settings)}, {2: Spirv.Texture(image), 3: Spirv.Texture(np.zeros((1, 1, 4), F32))}, compute_inputs(position) if stage else position)
                    output = output["image"][:, :3] if stage else output[0][:, :3]
                    output = quantize(output) if settings.get("PackedCanvas") and stage else output.astype(np.float16)
                    return mod.signal(output.astype(F32), mode=mode) * scale

                exact = run_luma_tonemap(shaders, mod, len(x), constants, textures, position, 1.0, mode=mode)[0]
                canvas, target, _ = run_luma_tonemap(shaders, mod, len(x), constants, textures, position, 1.0, mode=mode, dithering=1, PackedCanvas=1)
                truth = display(exact, dithering=0)
                shown_values = {"R11G11B10, no dither": np.round(display(quantize(exact), dithering=0)), "R11G11B10": np.round(display(quantize(target), dithering=1)), "16 bit": np.round(display(canvas.astype(np.float16), dithering=1))}
                # The compute final pass writes an image of the game's itself, in the same format as its canvas
                if tint == "neutral":
                    shown_values |= {"R11G11B10, compute": np.round(display(quantize(target), "_cs", dithering=1, PackedCanvas=1)), "16 bit, compute": np.round(display(canvas.astype(np.float16), "_cs", dithering=1))}
                found = {}
                for name, values in shown_values.items():
                    error = (values - truth).reshape(height, width // 8, 8, 3)
                    means = error.mean((0, 2))
                    found[name] = (np.percentile(np.abs(means), 95), np.abs(means).max(), error.std())
                results[mode, tint, level] = found
                print(f"     {'hdr' if mode == HDR else 'sdr'} {tint}, {level}: " + "; ".join(f"{name} {p95:.2f} / {largest:.2f}, {noise:.2f}" for name, (p95, largest, noise) in found.items()))
    for mode, name in ((HDR, "hdr"), (SDR, "sdr")):
        ramps = [found for (m, _, _), found in results.items() if m == mode]
        noise = {kind: max(found[kind][2] for found in ramps if kind in found) for kind in ramps[0]}
        bands = {kind: max(found[kind][1] for found in ramps if kind in found) for kind in ramps[0]}
        check(f"{name}: the 16 bit canvas has no bands on the display, and less noise than the dithered one", bands["16 bit"] < 0.5 and noise["16 bit"] < noise["R11G11B10"] and bands["16 bit"] <= bands["R11G11B10"] + 0.02 and bands["16 bit, compute"] < 0.5 and noise["16 bit, compute"] < noise["R11G11B10, compute"],
              f"largest error of 8x8 pixels {bands['R11G11B10, no dither']:.2f} (not dithered), {bands['R11G11B10']:.2f} -> {bands['16 bit']:.2f} code values, noise {noise['R11G11B10']:.2f} -> {noise['16 bit']:.2f}; compute: noise {noise['R11G11B10, compute']:.2f} -> {noise['16 bit, compute']:.2f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder")
    parser.add_argument("--step", type=int, default=7, help="of the captured frame's pixels, every one in this many per axis")
    arguments = parser.parse_args()
    started = time.perf_counter()
    live = os.path.join(arguments.folder, "live")
    with tempfile.TemporaryDirectory() as output:
        shaders = compile_all(arguments.folder, output)
        failed, printed = Native.run(output, [os.path.join(Native.HERE, "CanvasCheck.cpp")])
        print(printed, end="")
        check("CanvasCheck.cpp builds without warnings and passes", failed == 0)
    mod = Mod(shaders)
    check_interface(shaders)
    buffers, _, _ = check_live(shaders, mod, live, arguments.step)
    check_final_live(shaders, mod, live, arguments.step)
    check_branches(shaders, mod, buffers)
    check_curve(shaders, mod, buffers)
    check_whites(shaders, mod)
    check_last_image_ui(shaders, mod)
    check_outlines(shaders)
    check_copy(shaders)
    check_video(shaders, mod)
    check_hudless(shaders, mod)
    check_canvas_passes(shaders, mod, buffers, live, arguments.step)
    check_banding(shaders, mod, buffers)
    check("the passes that write the scene or the canvas: alpha 1", not transparent, ", ".join(sorted(transparent)))
    print(f"{len(failures)} failed, {time.perf_counter() - started:.1f} s")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
