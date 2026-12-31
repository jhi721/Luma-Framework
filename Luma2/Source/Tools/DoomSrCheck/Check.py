"""DOOM (2016): what replaces the game's TAA for the upscalers, on the CPU. No game and no GPU.

    python Check.py <folder with the game's TAA, 09C364F3.hlsl, as decompiled by spirv-cross, and its tile map, F3DB36F3.spv> [--game <DOOMx64vk.exe>]

Compiles the shaders as Core does for Vulkan, with warnings as failures, and runs their SPIR-V (DoomToneCheck's Spirv.py): the TAA's second
target against the game's own shader, the motion vectors against cameras projected here, the reactive mask, the exposure and the sharpening, and
what a scene below 100% needs against the same scene at 100%.
TaaInputsCheck.cpp has the C++ side, with the pause that frame generation stops in, and ScaleCheck.cpp the resolution scale's, with the engine's
code that it changes: --game also looks for them in the executable. VULKAN_SDK: for dxc. Needs Visual Studio."""
import argparse
import os
import re
import subprocess
import sys
import tempfile
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Native  # noqa: E402
import Spirv  # noqa: E402

F32 = np.float32
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "DOOM 2016", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
WIDTH, HEIGHT = 96, 54
CBUFFER, UAV = 48, 96  # Where Core moves b0 and u0 (Compiler::OWN_SPIRV_*_SHIFT)
failures = 0


def check(name, passed, detail=""):
    global failures
    print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
    failures += not passed


# ---- Shaders ----

def compile_all(folder, output):
    dxc = os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe")
    with open(os.path.join(folder, "09C364F3.hlsl")) as source:
        text = re.sub(r"^(Texture2D|SamplerState)", r"[[vk::combinedImageSampler]] \1", source.read(), flags=re.M)
    # spirv-cross leaves the gather's offsets out of its HLSL, not of its GLSL
    gather = "samp_tex4.GatherRed(_samp_tex4_sampler, winPos)"
    assert text.count(gather) == 1
    text = text.replace(gather, gather[:-1] + ", int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1))")
    game = os.path.join(output, "game.hlsl")
    with open(game, "w") as patched:
        patched.write(text)
    inputs = os.path.join(GAME, "Luma_DOOM_SRInputs.hlsl")
    sources = {"game": (game, "ps", "main")}
    sources |= {entry: (inputs, entry[-2:], entry) for entry in ("inputs_ps", "inputs_cs", "mask_ps", "mask_cs", "scaled_ps", "scaled_cs", "blur_ps", "blur_cs", "tiles_cs")}
    sources |= {entry: (os.path.join(GAME, "Luma_DOOM_Upscaled.hlsl"), entry[-2:], entry) for entry in ("upscaled_ps", "upscaled_cs", "history_ps", "history_cs")}
    sources["exposure"] = (os.path.join(GAME, "Luma_DOOM_SRExposure.cs_5_0.hlsl"), "cs", "main")
    sources["color"] = (os.path.join(GAME, "Luma_DOOM_SRColor.cs_5_0.hlsl"), "cs", "main")
    sources["core_rcas"] = (os.path.join(CORE, "Core", "Luma_RCAS_PS.hlsl"), "ps", "sharpen_ps")
    jobs = {}
    for name, (source, stage, entry) in sources.items():
        for development in (0, 1):
            command = [dxc, "-T", stage + "_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-I", GAME, "-I", CORE, source, "-Fo", os.path.join(output, f"{name}{development}")]
            if name != "game":
                command += ["-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", "64", "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"]
            for define in ["_VULKAN=1", f"DEVELOPMENT={development}"] + [f"LUMA_{cbuffer}_CB_INDEX=b{slot}, space7" for cbuffer, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11))]:
                command += ["-D", define]
            jobs[name, development] = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for (name, development), job in jobs.items():
        messages = job.communicate()[0]
        assert job.returncode == 0, f"{name}: {messages}"
        if name != "game":
            check(f"{name}, DEVELOPMENT {development}: compiles without warnings", "warning" not in messages, messages[:300])
    # Its own functions inlined
    tiles = os.path.join(output, "game_tiles")
    subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", "spirv-opt.exe"), "-O", os.path.join(folder, "F3DB36F3.spv"), "-o", tiles], check=True)
    return {name: Spirv.Shader(os.path.join(output, name + "0")) for name in sources} | {"game_tiles": Spirv.Shader(tiles)}


def check_code(output, game):
    core = os.path.join(LUMA2, "Source", "Core")
    for source, headers, more in (("TaaInputsCheck.cpp", "TaaInputs.hpp and PauseState.hpp", [os.path.join(core, "Effects", "MotionVectors", "MotionVectorObjects.cpp")]), ("ScaleCheck.cpp", "ResolutionScale.hpp, Engine.hpp and ScaleTrap.hpp", [])):
        sources = [os.path.join(HERE, source), os.path.join(core, "System", "MemoryScan.cpp"), *more]
        failed, printed = Native.run(output, sources, *([game] if game else []))
        if failed is None:
            check(f"{source} builds without warnings", False, printed)
            continue
        print(printed, end="")
        check(headers, failed == 0, f"{failed} failed")


# ---- A frame ----

NEAR, FAR = 3.0, 72000.0


class View:
    """A camera of the game's: x right, y down, z forward, at 16:9"""

    def __init__(self, origin, yaw=0.0, pitch=0.0, fov=77.6):
        cy, sy, cp, sp = np.cos(yaw), np.sin(yaw), np.cos(pitch), np.sin(pitch)
        self.right, self.forward = np.array([cy, sy, 0.0]), np.array([-sy * cp, cy * cp, sp])
        self.down = np.cross(self.forward, self.right)
        self.origin = np.array(origin, np.float64)
        self.y = np.tan(np.radians(fov) / 2)
        self.x = self.y * 16 / 9

    def corner(self, x, y):
        return np.append(self.forward + self.right * self.x * x + self.down * self.y * y, 5.0)

    def rows(self):
        """To UV and W"""
        rows = []
        for axis in (self.forward, self.right / self.x / 2 + self.forward / 2, self.down / self.y / 2 + self.forward / 2):
            rows.append(np.append(axis, -axis @ self.origin))
        return rows

    def project(self, world):
        offset = world - self.origin
        depth = offset @ self.forward
        return np.stack([offset @ self.right / depth / self.x / 2 + 0.5, offset @ self.down / depth / self.y / 2 + 0.5], -1), depth

    def unproject(self, uv, depth):
        return self.origin + (self.forward + self.right * self.x * (uv[:, :1] * 2 - 1) + self.down * self.y * (uv[:, 1:] * 2 - 1)) * depth[:, None]


def get_constants(view, previous, reactive=(1.0, 0.2, 0.05, 0.0), scale=(1.0, 1.0), extent=(WIDTH, HEIGHT)):
    size = [*extent, 1 / extent[0], 1 / extent[1]]
    high = [size, *previous.rows(), [0, 0, *size[2:]], [0, 0, 1, 0]] + [[0.1] * 4] * 6 + [size, [2, 2, 0.6437894, 0.0074365]]
    low = [[0, 0, -FAR / (FAR - NEAR), -FAR * NEAR / (FAR - NEAR)], view.corner(-1, -1), view.corner(1, -1), [*scale, 1 / scale[0], 1 / scale[1]], view.corner(-1, 1), view.corner(1, 1), [*view.origin, 1]]
    high, low = np.array(high, F32), np.array(low, F32)
    origin = np.append(low[6, :3], 1).astype(np.float64)
    # As TaaInputs.hpp's GetPreviousOrigin
    return [rows.tobytes() for rows in (high, low, np.array([[*(high[1:4].astype(np.float64) @ origin), 0], [*reactive]], F32))]


def to_device(depth):
    return FAR / (FAR - NEAR) - FAR * NEAR / (FAR - NEAR) / depth


def image(texels):
    """height x width x channels, as a texture"""
    full = np.ones((*texels.shape[:2], 4), F32)
    full[..., :texels.shape[2]] = texels
    return Spirv.Texture(full)


Y, X = (axis.ravel() for axis in np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), indexing="ij"))
UV = np.stack([(X + 0.5) / WIDTH, (Y + 0.5) / HEIGHT], -1)
POSITION = [X.astype(F32) + F32(0.5), Y.astype(F32) + F32(0.5), F32(0.5), F32(1)]
ID = [X.astype(np.uint32), Y.astype(np.uint32), np.uint32(0)]
COUNT = WIDTH * HEIGHT


def run_inputs(shaders, constants, textures):
    """[target 1, motion vectors], checked to be the same from both shaders"""
    buffers = {CBUFFER: b"".join(constants)}
    pixel = shaders["inputs_ps"].run(COUNT, buffers, textures, POSITION)
    compute = shaders["inputs_cs"].run(COUNT, buffers, textures, ID)
    results = [pixel[i][:, :2] for i in (0, 1)]
    for i in (0, 1):
        assert np.array_equal(results[i], compute["image", UAV + i][:, :2], equal_nan=True), "the compute shader differs"
    return results


def check_inputs(shaders):
    random = np.random.default_rng(3)
    origin = [16049.0, 1046.6, 4439.5]
    view = View(origin, 0.4, 0.2)
    previous = View(np.array(origin) + [3, -2, 1], 0.41, 0.195)
    depth = np.exp(random.uniform(np.log(3.2), np.log(5000), COUNT))
    depth[random.random(COUNT) < 0.1] = FAR
    device = np.minimum(to_device(depth), 1).astype(F32).reshape(HEIGHT, WIDTH, 1)
    # A third moves on its own, a part of that not at all
    velocity = np.ones((COUNT, 2), F32)
    moves = random.random(COUNT) < 0.35
    velocity[moves] = random.uniform(-0.05, 0.05, (moves.sum(), 2))
    still = moves & (random.random(COUNT) < 0.3)
    velocity[still] = 0
    colors = image(random.random((HEIGHT, WIDTH, 3)))
    constants = get_constants(view, previous)
    textures = {0: image(device), 1: image(velocity.reshape(HEIGHT, WIDTH, 2))}
    blur, motion = run_inputs(shaders, constants, textures)

    game = shaders["game"].run(COUNT, {0: constants[0], 1: constants[1]}, {2: textures[0], 3: textures[1], 4: colors, 5: colors, 6: colors}, POSITION)[1][:, :2]
    infinite = np.isinf(game[:, 0])
    same = np.array_equal(infinite, np.isinf(blur[:, 0]))
    error = np.abs(blur[~infinite] / game[~infinite] - 1).max()
    check("target 1 is the game's, infinite where nothing moves", same and infinite.any() and error < 1e-5, f"{infinite.mean():.0%} infinite, largest relative error {error:.1e}")

    # In doubles, from the camera's own axes. Of the depth the texture has.
    size = np.array([WIDTH, HEIGHT])
    seen = FAR * NEAR / (FAR - NEAR) / (FAR / (FAR - NEAR) - device.ravel().astype(np.float64))
    expected = (previous.project(view.unproject(UV, seen))[0] - UV) * size
    near = ~moves & (depth < 4000)
    error = np.abs(motion - expected)[near].max()
    check("motion vectors of the camera: previous - current, in pixels", error < 0.02 and np.abs(expected[near]).max() > 1, f"up to {np.abs(expected[near]).max():.1f} pixels, largest error {error:.4f}")
    error = np.abs(motion + velocity * size)[moves].max()
    check("motion vectors of moving objects", error < 1e-5 and (motion[still] == 0).all(), f"largest error {error:.1e}")
    check("motion vectors where the target was cleared to 1 aren't the clear's", (np.abs(motion[~moves]) < 40).all())

    motion = run_inputs(shaders, get_constants(view, view), {0: textures[0], 1: image(np.ones((HEIGHT, WIDTH, 2)))})[1]
    check("a still camera: nothing moves", np.abs(motion[depth < 4000]).max() < 0.01, f"up to {np.abs(motion[depth < 4000]).max():.4f} pixels")
    # Turned by half a circle: everything is behind it
    motion = run_inputs(shaders, get_constants(view, View(origin, 0.4 + np.pi, -0.2)), {0: textures[0], 1: image(np.ones((HEIGHT, WIDTH, 2)))})[1]
    check("no motion from behind the previous camera", (motion == 0).all())


def get_grid(width, height):
    """The pixels' indices, row by row"""
    return [axis.ravel() for axis in np.meshgrid(np.arange(width), np.arange(height))]


def get_ids(width, height):
    return [axis.astype(np.uint32) for axis in get_grid(width, height)] + [np.uint32(0)]


def get_positions(width, height):
    return [axis.astype(F32) + F32(0.5) for axis in get_grid(width, height)] + [F32(0.5), F32(1)]


def check_scaled(shaders, ratio):
    """A scene in a part of its targets, with rubbish next to it, against the same scene in all of them"""
    extent = np.array([256, 128])
    size = np.floor(extent * ratio)
    scale = size / extent
    width, height = size.astype(int)
    view = View([100, 200, 50], 0.4, 0.2)
    previous = View([101, 199.5, 50.3], 0.412, 0.194)

    def get_scene(pixels, garbage):
        """Smooth, so that the pixels of two sizes can be compared: a slope, and on the right a door that moves on its own"""
        x, y = (axis.reshape(pixels[1], pixels[0]) for axis in get_grid(*pixels))
        u, v = (x + 0.5) / pixels[0], (y + 0.5) / pixels[1]
        moves = u > 0.75
        depth = np.where(moves, 150.0, 400.0 + 300 * u + 200 * v)
        velocity = np.where(moves[..., None], np.stack([0.02 + 0.01 * v, -0.01 + 0.004 * u], -1) * (np.array(pixels) / extent), 1.0)
        textures = []
        for texels, rubbish in ((to_device(depth)[..., None], 0.0), (velocity, 0.9)):
            full = np.full((extent[1], extent[0], texels.shape[-1]), rubbish if garbage else np.nan)
            full[:pixels[1], :pixels[0]] = texels
            textures.append(image(full))
        return dict(enumerate(textures)), moves, depth

    whole, moves, depth = get_scene(extent, False)
    scene, scene_moves, scene_depth = get_scene((width, height), True)
    buffers = {CBUFFER: b"".join(get_constants(view, previous, extent=extent))}
    scaled_buffers = {CBUFFER: b"".join(get_constants(view, previous, scale=scale, extent=extent))}
    name = f"{ratio:.0%} of {extent[0]}x{extent[1]}, {width}x{height}: "

    pixel = shaders["scaled_ps"].run(width * height, scaled_buffers, scene, get_positions(width, height))
    compute = shaders["scaled_cs"].run(width * height, scaled_buffers, scene, get_ids(width, height))
    motion, copy = pixel[0][:, :2], pixel[1][:, 0]
    assert np.array_equal(motion, compute["image", UAV + 1][:, :2]) and np.array_equal(copy, compute["image", UAV + 3][:, 0]), "the compute shader differs"
    x, y = get_grid(width, height)
    uv = np.stack([(x + 0.5) / width, (y + 0.5) / height], -1)
    expected = (previous.project(view.unproject(uv, scene_depth.ravel()))[0] - uv) * size
    still = ~scene_moves.ravel()
    objects = -np.stack([0.02 + 0.01 * uv[:, 1], -0.01 + 0.004 * uv[:, 0]], -1) * size
    error = max(np.abs(motion - expected)[still].max(), np.abs(motion - objects)[~still].max())
    check(name + "motion vectors in the scene's pixels, and its depth", error < 0.02 and np.abs(expected).max() > 0.3 and np.array_equal(copy, scene[0].texels[:height, :width, 0].ravel()), f"largest error {error:.4f}")

    count = extent.prod()
    reference = shaders["inputs_ps"].run(count, buffers, whole, get_positions(*extent))[0][:, :2]
    blur = shaders["blur_ps"].run(count, scaled_buffers, scene, get_positions(*extent))[0][:, :2]
    assert np.array_equal(blur, shaders["blur_cs"].run(count, scaled_buffers, scene, get_ids(*extent))["image", UAV][:, :2]), "the compute shader differs"
    u = (get_grid(*extent)[0] + 0.5) / extent[0]
    inside = np.abs(u - 0.75) > 4 / width  # Not where the door's edge is another pixel
    length = lambda values: 1 / values[inside, 0] * extent[0]
    error = np.abs(length(blur) - length(reference)).max()
    depth_error = np.abs(blur[inside, 1] / reference[inside, 1] - 1).max()
    check(name + "the motion blur's input is the 100% one, at the borders too", error < 0.15 and depth_error < 0.015 and np.isfinite(reference).all(), f"{length(reference).min():.2f} to {length(reference).max():.2f} pixels, largest error {error:.3f}, of the depth {depth_error:.1%}")

    tile_ids = get_ids(*extent // 4)
    first = lambda result: result["image"][(tile_ids[0] % 16 == 0) & (tile_ids[1] % 16 == 0), :2]
    tiles = first(shaders["tiles_cs"].run(tile_ids[0].size, buffers, whole, tile_ids))
    high, low = np.frombuffer(buffers[CBUFFER][:14 * 16], F32).reshape(-1, 4), np.frombuffer(buffers[CBUFFER][14 * 16:21 * 16], F32).reshape(-1, 4)
    game = first(shaders["game_tiles"].run(tile_ids[0].size, {0: high[[4, 1, 2, 3, 13]].tobytes(), 1: low[[3, 0, 1, 2, 4, 5, 6]].tobytes()}, {2: whole[0], 3: whole[1]}, tile_ids))
    scaled = first(shaders["tiles_cs"].run(tile_ids[0].size, scaled_buffers, scene, tile_ids))
    check("the tile map at 100% is the game's", np.allclose(tiles, game, rtol=1e-4) and np.linalg.norm(game, axis=1).min() > 1e-4, f"{len(game)} tiles, largest error {np.abs(tiles - game).max():.1e}")
    # Many vectors are as long as the longest, at the game's limit, so the lengths tell more. In UV, as the game compares them.
    error = np.linalg.norm((scaled - game) * extent[0], axis=1).max()
    lengths, scaled_lengths = np.linalg.norm(game * extent[0], axis=1), np.linalg.norm(scaled * extent[0], axis=1)
    length_error = np.abs(scaled_lengths - lengths).max()
    check(name + "the tile map is the 100% one", length_error < 0.05 and error < 1, f"{lengths.min():.2f} to {lengths.max():.2f} pixels, largest error {length_error:.3f} in length, {error:.3f} in all")


def check_scaled_specials(shaders):
    """What isn't a number, where nothing moves and with a broken velocity"""
    count, extent = 512, np.array([128, 64])
    view = View([0, 0, 0])
    buffers = {CBUFFER: b"".join(get_constants(view, view, scale=(0.5, 0.5), extent=extent))}
    texels = np.zeros((64, 128, 2))
    texels[:, 32:] = np.nan  # The second tile, in the scene
    # A NaN isn't below 1: the camera's, of a broken depth
    textures = {0: image(np.where(np.isnan(texels[..., :1]), np.nan, 0.99)), 1: image(texels)}
    blur = shaders["blur_ps"].run(extent.prod(), buffers, textures, get_positions(*extent))[0][:, 0].reshape(64, 128)
    check("the motion blur's input: infinite where nothing moves, also instead of NaN", np.isposinf(blur).all())
    tiles = shaders["tiles_cs"].run(count, buffers, textures, get_ids(32, 16))["image"]
    written = ~np.isnan(tiles[:, 3])
    check("the tile map: 0 where nothing moves, also instead of NaN", written.sum() == 2 and (tiles[written, :2] == 0).all())
    velocity = np.full((64, 128, 2), 0.01)
    velocity[5, 5] = np.nan
    velocity[9, 9] = np.inf
    depth = np.full((64, 128, 1), 0.99)
    tiles = shaders["tiles_cs"].run(count, buffers, {0: image(depth), 1: image(velocity)}, get_ids(32, 16))["image"][:, :2]
    tiles = tiles[(get_ids(32, 16)[0] % 16 == 0) & (get_ids(32, 16)[1] % 16 == 0)]
    check("a broken pixel doesn't hide the tile's others", np.isfinite(tiles).all() and (np.abs(tiles) > 0).all(), f"{tiles.ravel()}")


def check_upscaled(shaders):
    source = np.random.default_rng(7).random((HEIGHT, WIDTH, 3)) ** 4 * 60
    clean = image(source)
    source[4, 4], source[8, 8], source[12, 12], source[16, 16], source[20, 20] = -3.0, np.nan, np.inf, -np.inf, 1e9
    source[24, 24] = [np.nan, 5.0, -1.0]
    broken = image(source)

    def run(name, texels, params, size):
        buffers = {CBUFFER: np.array(params, F32).tobytes()}
        pixel = shaders[name + "_ps"].run(size[0] * size[1], buffers, {0: texels}, get_positions(*size))[0]
        # More groups than the image has
        ids = get_ids(size[0] + 8, size[1] + 8)
        compute = shaders[name + "_cs"].run(ids[0].size, buffers, {0: texels}, ids)["image"].reshape(size[1] + 8, size[0] + 8, 4)
        assert np.array_equal(pixel, compute[:size[1], :size[0]].reshape(-1, 4)), "the compute shader differs"
        assert np.isnan(compute[size[1]:]).all() and np.isnan(compute[:, size[0]:]).all(), "written outside the scene"
        return pixel.reshape(size[1], size[0], 4)

    for sharpness in (0.0, 0.7):
        params = [WIDTH, HEIGHT, sharpness, 128]
        upscaled = run("upscaled", broken, params, (WIDTH, HEIGHT))
        valid = np.isfinite(upscaled).all() and (upscaled >= 0).all() and upscaled.max() <= 64512
        check(f"the upscaled image at sharpness {sharpness}: no negative, NaN or infinite value", valid)
        core = shaders["core_rcas"].run(COUNT, {CBUFFER: np.array(params, F32).tobytes()}, {0: clean}, POSITION)[0].reshape(HEIGHT, WIDTH, 4)
        same = np.array_equal(run("upscaled", clean, params, (WIDTH, HEIGHT))[..., :3], np.maximum(core[..., :3], 0))
        check(f"the upscaled image at sharpness {sharpness}: else as Core's sharpening", same)
    unsharpened, sharpened = (run("upscaled", clean, [WIDTH, HEIGHT, sharpness, 128], (WIDTH, HEIGHT)) for sharpness in (0, 0.7))
    check("sharpening does something", np.abs(sharpened - unsharpened).max() > 0.1)
    unsharpened = run("upscaled", broken, [WIDTH, HEIGHT, 0, 128], (WIDTH, HEIGHT))
    check("what each becomes", (unsharpened[4, 4, :3] == 0).all() and (unsharpened[8, 8, :3] == 0).all() and (unsharpened[12, 12, :3] == 64512).all() and (unsharpened[16, 16, :3] == 0).all() and (unsharpened[24, 24, :3] == [0, 5, 0]).all())

    half = (WIDTH // 2, HEIGHT // 2)
    history = run("history", clean, [*half, 0, 128], half)[..., :3]
    expected = clean.texels[..., :3].reshape(half[1], 2, half[0], 2, 3).mean((1, 3))
    check("the accumulation buffer's copy: the mean of what a scene's pixel covers", np.allclose(history, expected, rtol=1e-5))
    history = run("history", broken, [*half, 0, 128], half)
    check("the accumulation buffer's copy: no negative, NaN or infinite value", np.isfinite(history).all() and (history >= 0).all() and history.max() <= 64512)


def check_mask(shaders):
    count = 64
    position = [np.arange(count, dtype=F32) + F32(0.5), F32(0.5), F32(0.5), F32(1)]
    opaque = np.full((1, count, 3), 0.05)
    scene = opaque.copy()
    scene[0, 16:32, 1] = 2.0  # Fire
    scene[0, 32:48] = 0.06  # Thin smoke
    scene[0, 48:] = 2.0  # The sky
    depth = np.full((1, count, 1), 0.99)
    depth[0, 48:] = 1.0
    view = View([0, 0, 0])
    still = np.zeros(count)

    def run_both(exposure=4.0, colors=scene, before=still, motion=0.0, **options):
        """The mask and the reactivity. before: the previous frame's reactivity, motion: how many pixels to the right it is"""
        buffers = {CBUFFER: b"".join(get_constants(view, view, extent=(count, 1), **options))}
        textures = {0: image(depth), 2: image(colors), 3: image(opaque), 4: image(np.full((1, 1, 1), exposure)), 5: image(np.reshape(before, (1, count, 1))), 6: image(np.full((1, count, 2), [motion, 0.0]))}
        pixel = shaders["mask_ps"].run(count, buffers, textures, position)
        compute = shaders["mask_cs"].run(count, buffers, textures, [np.arange(count, dtype=np.uint32), np.uint32(0), np.uint32(0)])
        results = [pixel[i][:, 0] for i in (0, 1)]
        assert all(np.array_equal(result, compute["image", UAV + slot][:, 0]) for result, slot in zip(results, (2, 5))), "the compute shader differs"
        return results

    def run(*arguments, **options):
        return run_both(*arguments, **options)[0]

    mask = run()
    check("mask: 0.9 for the fire, 0 without transparents, for thin smoke and in the sky", np.allclose(mask, np.repeat([0, 0.9, 0, 0], 16)))
    expected = 8 / 9 - 0.2 / 1.2
    mask = run(reactive=(1.0, 0.0, 0.05, 0.0))
    check("mask without a threshold: the exposed and tonemapped difference", np.allclose(mask[16:32], expected, atol=1e-5) and np.allclose(mask[32:48], 0.24 / 1.24 - 0.2 / 1.2, atol=1e-5) and (mask[48:] == 0).all())
    check("mask: never above 0.9", np.allclose(run(reactive=(4.0, 0.0, 0.05, 0.0))[16:32], 0.9))
    check("mask: by the exposure", (run(0.02)[16:32] == 0).all())

    dark = opaque.copy()
    dark[0, 16:32] = [-0.25, 0.05, 0.05]  # A pole at an exposure of 4
    lowest = run(colors=dark, reactive=(1.0, 0.0, 0.05, 0.0))[16:32]
    check("mask: a negative color is black", np.allclose(lowest, 0.2 / 1.2, atol=1e-5), f"{lowest.max():.3f}")

    # With the previous frame's
    follow = (1.0, 0.2, 0.05, 1.0)
    fire = run_both()[1]
    check("reactivity: without the threshold, for the next frame", np.allclose(fire[16:32], expected, atol=1e-5) and (fire[48:] == 0).all())
    check("mask: 0 for what stays, glass and lamps", (run(before=fire, reactive=follow) == 0).all())
    check("mask: 0 for its edges, a pixel off by the jitter", (run(before=np.roll(fire, 1), reactive=follow) == 0).all())
    check("mask: 0 for what stays on a surface that moves", (run(before=np.roll(fire, 9), motion=9.0, reactive=follow) == 0).all())
    check("mask: 0.9 for what appears", np.allclose(run(reactive=follow)[16:32], 0.9))
    check("mask: 0.9 for what went out, it is still in the history", np.allclose(run(colors=opaque, before=fire, reactive=follow)[17:31], 0.9))
    check("mask: 0.9 where a surface moves under what doesn't follow it", np.allclose(run(before=fire, motion=20.0, reactive=follow)[16:32], 0.9))
    check("mask: every transparent with a change of 0", np.allclose(run(before=fire, reactive=(1.0, 0.2, 0.0, 1.0)), run()))


def check_color(shaders):
    """The scene in place: only what the game's R11G11B10_FLOAT couldn't hold is written, the interpreter has NaN for the rest"""
    values = [[0, 0, 0], [0.5, 2, 300], [64512, 1, 0], [-0.1, 0.2, 3], [1, np.nan, 2], [np.inf, 1, -np.inf]]
    texels = np.concatenate([np.array(values, F32), np.full((len(values), 1), 0.3, F32)], -1)[None]
    written = shaders["color"].run(len(values), {}, {UAV: Spirv.Texture(texels)}, [np.arange(len(values), dtype=np.uint32), np.uint32(0), np.uint32(0)])["image"]
    check("the scene: pixels in range aren't written", np.isnan(written[:3]).all())
    check("the scene: negative and NaN give 0, infinity the largest, alpha 1", np.allclose(written[3:], [[0, 0.2, 3, 1], [1, 0, 2, 1], [64512, 1, 0, 1]]))


def check_exposure(shaders):
    def run(value, multiplier=0.970874, setting=1.0):
        buffers = {CBUFFER: np.array([multiplier, 0, 0, 0], F32).tobytes(), (7, 13): shaders["exposure"].pack((7, 13), {"Exposure": setting})}
        return shaders["exposure"].run(1, buffers, {0: image(np.full((2, 2, 1), value))}, [np.uint32(0)] * 3)["image"][0, 0]

    check("exposure: the game's, the tonemap's constants and the setting", np.isclose(run(3.0), 2.912622) and np.isclose(run(3.0, setting=1.5), 4.368933))
    check("exposure: never 0, negative or NaN", run(0.0) > 0 and run(3.0, setting=0.0) > 0 and run(np.nan) == 1 and run(1e30) <= 65504)


def check_rcas(shaders):
    # After SMAA: the tonemapped canvas, gamma encoded, up to the display's peak (SDR, 450 and 1000 nits at a paper white of 120)
    for peak in (1.0, (450 / 120) ** (1 / 2.2), (1000 / 120) ** (1 / 2.2)):
        levels = np.random.default_rng(6).random((HEIGHT // 9, WIDTH // 8, 3))
        levels[::2, ::3], levels[1::2, ::3] = 1, 0  # Highlights at the peak, and black
        canvas = np.kron(levels * peak, np.ones((9, 8, 1)))
        canvas[:, 1:] = (canvas[:, 1:] + canvas[:, :-1]) / 2  # The columns' edges, antialiased
        run = lambda top: shaders["core_rcas"].run(COUNT, {CBUFFER: np.array([WIDTH, HEIGHT, 1, top], F32).tobytes()}, {0: image(canvas)}, POSITION)[0].reshape(HEIGHT, WIDTH, 4)[..., :3]
        sharpened, unlimited = run(peak), run(128)
        highlights = (canvas > peak * 0.9999).all(-1)
        check(f"sharpening the canvas up to {peak:.2f}: edges don't go past its range, and need that limit", sharpened.min() > -1e-3 and sharpened.max() < peak * 1.001 and unlimited.max() > peak * 1.01 and np.abs(sharpened - canvas).max() > 0.02, f"{sharpened.min():.4f} to {sharpened.max():.4f}, {unlimited.max():.4f} without it")
        check(f"sharpening the canvas up to {peak:.2f}: highlights at the peak stay", highlights.sum() > 100 and np.allclose(sharpened[highlights], peak, atol=1e-3))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder")
    parser.add_argument("--game", help="DOOMx64vk.exe")
    arguments = parser.parse_args()
    started = time.perf_counter()
    with tempfile.TemporaryDirectory() as output:
        shaders = compile_all(arguments.folder, output)
        check_code(output, arguments.game)
    check_inputs(shaders)
    for ratio in (2 / 3, 0.58, 0.5):
        check_scaled(shaders, ratio)
    check_scaled_specials(shaders)
    check_upscaled(shaders)
    check_mask(shaders)
    check_color(shaders)
    check_exposure(shaders)
    check_rcas(shaders)
    print(f"{failures} failed, {time.perf_counter() - started:.1f} s")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
