"""DOOM Eternal: what replaces the game's TAA for the upscalers, on the CPU. No game and no GPU.

    python Check.py <folder with the game's SPIR-V, <hash>.cs.spv> <folder with the TAA's captures> [--game <the game's folder>] [--quiet] [--mutations]

Compiles Luma_DoomEternal_SRInputs.hlsl as Core does for Vulkan, with warnings as failures, and runs its SPIR-V (DoomToneCheck's Spirv.py): the motion blur's
input and the motion vectors against the game's own TAAs, the reactive mask on made up scenes and on the captured one, the exposure and the output; at 50%
and 67% the motion blur's input against the game's pass in front of its own DLSS, and the plain upscale.
TaaInputsCheck.cpp has the C++ side: TaaInputs.hpp on the captured weights, who draws a frame, and with --game Engine.hpp in both executables. CameraCheck.cpp: frame
generation's camera, from the TAA's constants in two frames, on made up ones in motion and on the captured one, against the velocity fill's formula, which view is the
last frame's, and the constants' places against the SPIR-V. Main.cpp: what has to agree with these files. --mutations: faults put into all of it on purpose, each of which has to fail. VULKAN_SDK: for dxc
and the SPIR-V tools. Needs Visual Studio."""
import argparse
import concurrent.futures
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Native  # noqa: E402
import Spirv  # noqa: E402

F32 = np.float32
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "DOOM Eternal", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
FILE = "Luma_DoomEternal_SRInputs.hlsl"
HEADERS = [os.path.join(LUMA2, "Source", "Games", "DOOM Eternal", name) for name in ("TaaInputs.hpp", "Engine.hpp")]
EXECUTABLES = ("DOOMEternalx64vk.exe", os.path.join("doomSandBox", "DOOMSandBox64vk.exe"))
ENTRIES = ("inputs_cs", "motion_blur_cs", "mask_cs", "exposure_cs", "output_cs", "upscale_cs", "scene_cs")
# The TAA's hash: the binding of its velocity target, history and color target in set 1. The second pair has the geometry's ids and the ghosting mask.
TAAS = {"46621C16": (3, 4, 5), "06E5D9BB": (3, 4, 5), "83AC5FCA": (4, 5, 8), "6B872615": (4, 5, 8)}
FILLS = ("F5FCEACE", "1FEE4474")  # What writes the camera's motion into the velocity: NVIDIA's and AMD's
NO_TAA = "6A55AA44"  # What the game runs in place of the TAA, also in front of its own DLSS
SETTINGS = (7, 13)
CBUFFER, SAMPLERS, UAV = 48, 64, 96  # Where Core moves b0, s0 and u0 (Compiler::OWN_SPIRV_*_SHIFT)
WIDTH, HEIGHT = 64, 40
CAPTURE = (3840, 2160)
results = []


def check(name, passed, detail=""):
    results.append((bool(passed), name, detail))


def tool(name, *arguments, **options):
    return subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", name + ".exe"), *arguments], capture_output=True, text=True, **options)


# ---- Shaders ----

# Signed integers, which only the game's shaders divide
Spirv.BINARY |= {135: lambda a, b: np.trunc(np.asarray(a, np.float64) / b).astype(np.int32), 139: np.mod}


class Shader(Spirv.Shader):
    """Also with group shared arrays of scalars: they are made ones of vectors with one component"""

    def __init__(self, path):
        super().__init__(path)
        for variable, (pointer, storage) in self.variables.items():
            if storage != 4:
                continue
            _, (element, length) = self.types[self.types[pointer][1][1]]
            if self.types[element][0] in (21, 22):
                vector, array, new_pointer = (("shared", variable, i) for i in range(3))
                self.types |= {vector: (23, (element, 1)), array: (28, (vector, length)), new_pointer: (32, (storage, array))}
                self.variables[variable] = new_pointer, storage

    def _execute(self, op, w, values, memory, pointers, incoming, mask, count):
        place = w[0] if op == 62 else w[2] if op == 61 else None
        shared = memory.get(pointers[place][0]) if place in pointers and not isinstance(pointers[place][0], bytes) else None
        if isinstance(shared, Spirv.Shared) and len(shared.data) == 1:
            index = pointers[place][1][0]
            if op == 62:
                shared.store(index, [values[w[1]]], mask)
            else:
                values[w[1]] = shared.load(index, mask)[0]
            return None
        return super()._execute(op, w, values, memory, pointers, incoming, mask, count)


class Loaded(Spirv.Texture):
    """0 outside of it, as a robust texelFetch: for the game's shaders, which rely on it"""

    def fetch(self, x, y):
        inside = (x >= 0) & (x < self.width) & (y >= 0) & (y < self.height)
        return np.where(inside[..., None], super().fetch(x, y), F32(0))


class Recorder(Spirv.Texture):
    """Remembers where it is read"""

    def __init__(self, texels):
        super().__init__(texels)
        self.reads = []

    def sample(self, u, v):
        self.reads.append(np.stack(np.broadcast_arrays(u, v), -1).astype(np.float64))
        return super().sample(u, v)


class Sampler:
    def __init__(self, point=False):
        self.point = point

    def view(self, texture):
        return Spirv.PointTexture(texture.texels) if self.point and not isinstance(texture, (Loaded, Recorder)) else texture


def flatten(source, output):
    tool("spirv-opt", "--preserve-bindings", "-O", source, "-o", output, check=True)
    return Shader(output)


def compile_ours(folder, output, developments=(0, 1)):
    """Returns the shaders of the first"""
    jobs = {}
    for entry in ENTRIES:
        for development in developments:
            command = [os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe"), "-T", "cs_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-WX", "-I", folder, "-I", GAME, "-I", CORE]
            command += ["-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", str(SAMPLERS), "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"]
            for define in ["_VULKAN=1", "_D3D11=0", "_D3D12=0", f"DEVELOPMENT={development}", "TEST=0"] + [f"LUMA_{name}_CB_INDEX=b{slot}, space7" for name, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]:
                command += ["-D", define]
            path = os.path.join(output, f"{entry}{development}")
            jobs[entry, development] = path, subprocess.Popen([*command, os.path.join(folder, FILE), "-Fo", path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for (entry, development), (path, job) in jobs.items():
        messages = job.communicate()[0]
        assert job.returncode == 0, messages[:800]
        validation = tool("spirv-val", "--target-env", "vulkan1.0", path)
        check(f"{entry}, DEVELOPMENT {development}: compiles without warnings, valid SPIR-V", validation.returncode == 0, validation.stderr[:400])
    return {entry: Shader(os.path.join(output, f"{entry}{developments[0]}")) for entry in ENTRIES}


# ---- Inputs ----

def get_ids(width, height):
    columns, rows = np.meshgrid(np.arange(width, dtype=np.uint32), np.arange(height, dtype=np.uint32))
    return [columns.ravel(), rows.ravel(), np.uint32(0)]


IDS = get_ids(WIDTH, HEIGHT)
COUNT = WIDTH * HEIGHT


def expand(texels):
    """height x width (x channels) to 4 channels"""
    texels = np.asarray(texels, F32)
    texels = texels[..., None] if texels.ndim == 2 else texels
    full = np.zeros((*texels.shape[:2], 4), F32)
    full[..., 3] = 1
    full[..., :texels.shape[2]] = texels
    return full


def image(texels, kind=Spirv.Texture):
    return kind(expand(texels))


def flat(*value):
    return image(np.broadcast_to(np.asarray(value, F32), (HEIGHT, WIDTH, len(value))))


def get_constants(size=(WIDTH, HEIGHT), blur=(64.0, 40.0, 0.5, 0.05), weapon=(0.3, 0.01), reactive=(1.0, 0.2, 0.05, 0.0), layers=0.0, render=None):
    """[the game's in set 0, in set 1, Luma's of both]. size: the output's. render: the scene's, if it's another one."""
    view = np.zeros((14, 4), F32)
    view[0], view[1], view[2] = [0, 0, -1.00001, -0.0600004], [0, 1.24481, 0, 0], [*size, 0, 0]
    view[3:6] = np.array([-0.0181497, 0.243885, -0.000737097, 0.107286, 0.680291, -0.0093357, 0, -0.00323988, 0, 0, 0, 0]).reshape(3, 4)
    view[6], view[7, :2] = blur, weapon
    view[11, 3], view[12] = size[0], [size[1], 1, 1, 1]
    view[13] = [0.05, 0.03, 0, 0]
    sizes = [*size, 1 / size[0], 1 / size[1]]
    instance = np.array([sizes, sizes, sizes, [0.1, 0, 0, 0]], F32)
    luma = np.array([[*reactive], [layers, 0, *(render or size)]], F32)
    return view.tobytes(), instance.tobytes(), view.tobytes() + instance.tobytes() + luma.tobytes()


SAMPLER_BINDINGS = {SAMPLERS: Sampler(), SAMPLERS + 1: Sampler(point=True)}


# ---- The motion vectors and the motion blur's input ----

def run_game(game, taa, constants, depth, velocity, scene, history, ids=None, last_mask=None):
    random = np.random.default_rng(1)
    textures = {3: image(depth, Loaded), 4: scene, (1, 1): image(velocity), (1, 2): scene, (1, TAAS[taa][1]): history}
    if TAAS[taa][0] == 4:
        textures |= {(1, 3): image(random.integers(0, 5, (HEIGHT, WIDTH)) if ids is None else ids), (1, 7): image(np.zeros((HEIGHT, WIDTH)) if last_mask is None else last_mask)}
    textures |= {2: Sampler(point=True), 5: Sampler()}
    # The light grid's constants aren't read
    return game.run(COUNT, {0: constants[0], 1: bytes(4096), (1, 0): constants[1]}, textures, IDS)


def make_velocity(random):
    velocity = random.uniform(-0.03, 0.03, (HEIGHT, WIDTH, 2))
    velocity[random.random((HEIGHT, WIDTH)) < 0.3] = 0
    velocity[:, 40:] = 0
    return velocity.astype(F32)


def check_inputs(ours, games):
    random = np.random.default_rng(3)
    scene, history = image(random.random((HEIGHT, WIDTH, 3)) * 4), image(random.random((HEIGHT, WIDTH, 3)) * 4)
    # The sky, the weapon with its own depth range and what is in between. With equal neighbors.
    depth = np.choose(random.integers(0, 4, (HEIGHT, WIDTH)), [np.zeros((HEIGHT, WIDTH)), random.uniform(0.7, 0.95, (HEIGHT, WIDTH)), 10 ** random.uniform(-5, -1, (HEIGHT, WIDTH)), np.full((HEIGHT, WIDTH), 0.01)]).astype(F32)
    velocity = make_velocity(random)
    for case, options in (("", {}), (", long blurs", {"blur": (1920.0, 1080.0, 2.0, 0.01), "weapon": (0.1, 0.2)})):
        constants = get_constants(**options)
        blur, motion = (ours[entry].run(COUNT, {CBUFFER: constants[2]}, {0: image(depth), 1: image(velocity), **SAMPLER_BINDINGS}, IDS)["image", UAV][:, :2] for entry in ("motion_blur_cs", "inputs_cs"))
        for taa, game in games.items():
            expected = run_game(game, taa, constants, depth, velocity, scene, history)["image", (1, TAAS[taa][0])][:, :2]
            still = np.isinf(expected[:, 0])
            same = np.array_equal(still, np.isinf(blur[:, 0])) and np.isfinite(expected[~still]).all()
            error = np.abs(blur[~still] / expected[~still] - 1).max()
            depth_error = np.abs(blur[:, 1] / expected[:, 1] - 1).max()
            check(f"the motion blur's input is the one of {taa}{case}", same and 0.05 < still.mean() < 0.95 and error < 1e-5 and depth_error < 1e-5, f"{still.mean():.0%} infinite, largest relative errors {error:.1e} and {depth_error:.1e}")
    check("motion vectors: the velocity of the pixel itself, in pixels, turned around", np.abs(motion + velocity.reshape(-1, 2) * [WIDTH, HEIGHT]).max() < 1e-5)
    broken = velocity.copy()
    broken[3, 3], broken[5, 5], broken[7, 7], broken[9, 9] = np.nan, [np.inf, 0], [0, -np.inf], [1e6, 0]
    motion = ours["inputs_cs"].run(COUNT, {CBUFFER: constants[2]}, {0: image(depth), 1: image(broken), **SAMPLER_BINDINGS}, IDS)["image", UAV][:, :2].reshape(HEIGHT, WIDTH, 2)
    check("motion vectors: 0 for what isn't a number, or too large", (motion[[3, 5, 7, 9], [3, 5, 7, 9]] == 0).all() and np.isfinite(motion).all())


def check_direction(ours, games):
    """Where the game's TAAs read their history, against where the motion vector points"""
    velocity = np.broadcast_to(np.array([5.3 / WIDTH, -3.6 / HEIGHT], F32), (HEIGHT, WIDTH, 2))
    depth = np.full((HEIGHT, WIDTH), 0.01, F32)
    constants = get_constants()
    motion = ours["inputs_cs"].run(COUNT, {CBUFFER: constants[2]}, {0: image(depth), 1: image(velocity), **SAMPLER_BINDINGS}, IDS)["image", UAV][:, :2]
    pointed = np.stack(IDS[:2], -1) + 0.5 + motion
    inside = ((pointed > 3) & (pointed < np.array([WIDTH, HEIGHT]) - 3)).all(-1)
    scene = image(np.random.default_rng(2).random((HEIGHT, WIDTH, 3)))
    for taa, game in games.items():
        history = Recorder(expand(np.random.default_rng(4).random((HEIGHT, WIDTH, 3))))
        run_game(game, taa, constants, depth, velocity, scene, history, ids=np.zeros((HEIGHT, WIDTH)))
        reads = [read.reshape(COUNT, 2) * [WIDTH, HEIGHT] for read in history.reads if read.size == COUNT * 2]
        distance = np.min([np.abs(read - pointed).max(-1) for read in reads], 0)[inside].max() if reads else np.inf
        check(f"the motion vector points where {taa} reads its history", distance < 1.01, f"{len(reads)} reads, the nearest within {distance:.2f} pixels")


def check_return(games):
    """The game's TAA after an upscaler, which leaves the ghosting mask as it was: whatever is in it, the picture is made of this frame and the history"""
    random = np.random.default_rng(8)
    scene, history = random.random((HEIGHT, WIDTH, 3)) * 4, random.random((HEIGHT, WIDTH, 3)) * 4
    velocity, depth = make_velocity(random), random.uniform(0.001, 0.1, (HEIGHT, WIDTH))
    for taa in ("83AC5FCA", "6B872615"):
        made = [run_game(games[taa], taa, get_constants(), depth, velocity, image(scene), image(history), last_mask=mask)["image", (1, 8)][:, :3] for mask in (np.zeros((HEIGHT, WIDTH)), np.ones((HEIGHT, WIDTH)), random.random((HEIGHT, WIDTH)))]
        valid = all(np.isfinite(picture).all() and picture.min() >= 0 and picture.max() <= 8 for picture in made)
        check(f"{taa} draws from any ghosting mask without rubbish", valid, f"up to {max(picture.max() for picture in made):.2f} from up to 4")


# ---- A smaller scene ----

def check_render_scale(ours, no_taa):
    random = np.random.default_rng(9)
    for percent in (50, 67):
        size = tuple((side * percent + 50) // 100 for side in (WIDTH, HEIGHT))
        depth = random.uniform(0.001, 0.9, (size[1], size[0])).astype(F32)
        velocity = random.uniform(-0.03, 0.03, (size[1], size[0], 2)).astype(F32)
        velocity[:, size[0] // 2:size[0] // 2 + 4] = 0
        constants = get_constants(render=size)
        textures = {0: image(depth), 1: image(velocity), **SAMPLER_BINDINGS}
        motion = ours["inputs_cs"].run(size[0] * size[1], {CBUFFER: constants[2]}, textures, get_ids(*size))["image", UAV][:, :2]
        check(f"at {percent}%: the motion vectors are in rendered pixels", np.abs(motion + velocity.reshape(-1, 2) * size).max() < 1e-5)

        made = ours["motion_blur_cs"].run(COUNT, {CBUFFER: constants[2]}, textures, IDS)["image", UAV][:, :2]
        view = np.frombuffer(constants[0], F32).reshape(14, 4)
        scene = random.random((size[1], size[0], 3)) * 4
        game_view = np.concatenate([view[:3], view[6:14]]).tobytes()  # Without the TAA's kernel
        expected = no_taa.run(COUNT, {0: game_view, 1: bytes(4096), (1, 0): constants[1]}, {2: image(depth), 3: Sampler(point=True), (1, 1): image(velocity), (1, 2): image(scene, Loaded)}, IDS)["image", (1, 3)][:, :2]
        # At the border the TAA, and so Luma, has nothing outside of the image, where this pass has the border again
        inside = ((np.stack(IDS[:2], -1) >= 1) & (np.stack(IDS[:2], -1) < np.array([WIDTH, HEIGHT]) - 1)).all(-1)
        still = np.isinf(expected[:, 0])
        moves = inside & ~still
        error = max(np.abs(made[moves, 0] / expected[moves, 0] - 1).max(), np.abs(made[inside, 1] / expected[inside, 1] - 1).max())
        check(f"at {percent}%: the motion blur's input is the one of {NO_TAA}", np.array_equal(np.isinf(made[inside, 0]), still[inside]) and 0.02 < still.mean() < 0.9 and error < 1e-5 and not np.isnan(made).any(), f"largest relative error {error:.1e}")

        upscale = lambda color: ours["upscale_cs"].run(COUNT, {CBUFFER: constants[2]}, {0: image(color), **SAMPLER_BINDINGS}, IDS)["image"].reshape(HEIGHT, WIDTH, 4)
        columns, rows = np.meshgrid(np.arange(size[0]) + 0.5, np.arange(size[1]) + 0.5)
        ramp = np.stack([columns / size[0], rows / size[1], np.full_like(columns, 7.0)], -1)
        made = upscale(ramp)
        columns, rows = np.meshgrid((np.arange(WIDTH) + 0.5) / WIDTH, (np.arange(HEIGHT) + 0.5) / HEIGHT)
        limit = lambda position, side: np.clip(position, 0.5 / side, 1 - 0.5 / side)
        expected = np.stack([limit(columns, size[0]), limit(rows, size[1]), np.full_like(columns, 7.0), np.ones_like(columns)], -1)
        check(f"at {percent}%: without an upscaler the whole scene is in the output, filtered", np.abs(made - expected).max() < 1 / 256, f"off by {np.abs(made - expected).max():.1e}")
        odd = scene.copy()
        odd[1, 1], odd[3, 3], odd[5, 5], odd[7, 7] = np.nan, -5.0, np.inf, -np.inf
        made = upscale(odd)
        check(f"at {percent}%: that is finite, not negative, with an alpha of 1", np.isfinite(made).all() and made.min() >= 0 and made.max() <= 64512 and (made[..., 3] == 1).all())


# ---- The reactive mask ----

def run_mask(ours, scene, opaque, exposure=1.0, depth=None, previous=None, motion=(0, 0), before=None, after=None, reactive=(1.0, 0.2, 0.05), size=(WIDTH, HEIGHT)):
    """[mask, reactivity]. `scene` and so on: height x width x 3. All of it is as large as the scene, whatever the output's size."""
    zeros = np.zeros((size[1], size[0]))
    constants = get_constants((size[0] * 2, size[1] * 2), render=size, reactive=(*reactive, float(previous is not None)), layers=float(before is not None))
    unused = image(np.full((size[1], size[0], 3), np.nan))
    textures = {0: image(zeros + 0.01 if depth is None else depth), 2: image(scene), 3: image(opaque), 4: image([[exposure]]), 5: unused if previous is None else image(previous, Loaded), 6: image(np.broadcast_to(np.asarray(motion, F32), (size[1], size[0], 2)))}
    textures |= {7: unused if before is None else image(before), 8: unused if after is None else image(after), **SAMPLER_BINDINGS}
    made = ours["mask_cs"].run(size[0] * size[1], {CBUFFER: constants[2]}, textures, get_ids(*size))
    return [made["image", UAV + i][:, 0].reshape(size[1], size[0]) for i in (0, 1)]


def check_mask(ours, games):
    random = np.random.default_rng(6)
    opaque = random.random((HEIGHT, WIDTH, 3)) * 0.5
    glass = np.zeros((HEIGHT, WIDTH), bool)
    glass[10:20, 10:20] = True
    scene = opaque + glass[..., None] * np.array([3.0, 0.5, 0])
    is_glass = lambda mask, where=glass: np.array_equal(mask >= 0.89, where) and (mask[~where] == 0).all() and mask.max() < 0.901

    mask, reactivity = run_mask(ours, scene, opaque)
    check("the mask of new transparents: 0.9, and 0 without", is_glass(mask))
    expected = np.abs(scene / (1 + scene) - opaque / (1 + opaque)).max(-1)
    check("their reactivity: the difference of the tonemapped scenes", np.abs(reactivity - expected).max() < 1e-6)
    check("the scene's brightness doesn't change it with the exposure", np.abs(run_mask(ours, scene * 64, opaque * 64, 1 / 64)[1] - expected).max() < 1e-6)
    check("the opaque scene alone isn't reactive", (run_mask(ours, opaque, opaque)[0] == 0).all())
    # 1/255 and less stay in the texture's steps
    check("static glass doesn't stay reactive", (run_mask(ours, scene, opaque, previous=np.round(reactivity * 255) / 255)[0] == 0).all())
    check("transparents that left are, for a frame, but for their edge", is_glass(run_mask(ours, opaque, opaque, previous=reactivity)[0], where=~dilate(~glass)))
    moved = np.roll(glass, (2, 3), (0, 1))
    moved_scene = opaque + moved[..., None] * np.array([3.0, 0.5, 0])
    flat_opaque = np.full_like(opaque, 0.2)
    held = run_mask(ours, flat_opaque + moved[..., None] * 3.0, flat_opaque, previous=run_mask(ours, flat_opaque + glass[..., None] * 3.0, flat_opaque)[1], motion=(-3, -2))[0]
    check("glass that moves with its motion vectors isn't", (held == 0).all())
    jumped = run_mask(ours, moved_scene, opaque, previous=reactivity)[0]
    check("glass that moves without them is, where it is new", (jumped[moved & ~dilate(glass)] > 0.89).all())
    border = np.zeros((HEIGHT, WIDTH), bool)
    border[:, -6:] = True
    entering = flat_opaque + border[..., None] * 3.0
    check("glass at the border, whose motion vectors point out of the image, isn't", (run_mask(ours, entering, flat_opaque, previous=run_mask(ours, entering, flat_opaque)[1], motion=(5, 0))[0][border] == 0).all())
    sky = np.zeros((HEIGHT, WIDTH)) + 0.01
    sky[:, :15] = 0
    check("nothing is in the sky, whose clouds the opaque scene doesn't have", is_glass(run_mask(ours, scene, opaque, depth=sky)[0], where=glass & (sky > 0)))
    check("without a threshold: the reactivity, up to 0.9", np.abs(run_mask(ours, scene, opaque, reactive=(2.0, 0.0, 0.0))[0] - np.minimum(expected * 2, 0.9)).max() < 1e-6)

    # Far glass, the blur of all of it, then near glass
    blur = lambda color: sum(np.roll(color, (y, x), (0, 1)) for y in (-3, 0, 3) for x in (-3, 0, 3)) / 9
    opaque[:, 32:34] = 5.0  # An edge that the blur changes
    far = opaque + glass[..., None] * np.array([3.0, 0.5, 0])
    after = blur(far)
    near = np.zeros((HEIGHT, WIDTH), bool)
    near[25:35, 40:55] = True
    final = after + near[..., None] * 3.0
    assert (np.abs(run_mask(ours, final, opaque)[0] - (glass | near) * 0.9) > 0.1).any(), "the blur has to be visible"
    check("with a depth of field: the glass behind and in front of it, not the blur", is_glass(run_mask(ours, final, opaque, before=far, after=after)[0], where=glass | near))
    check("with a depth of field but without its copies: nothing", (run_mask(ours, opaque, opaque)[0] == 0).all())


def dilate(mask):
    return np.logical_or.reduce([np.roll(mask, (y, x), (0, 1)) for y in (-1, 0, 1) for x in (-1, 0, 1)])


def load_capture(folder, binding, kind, channels):
    width, height = CAPTURE
    texels = np.memmap(glob.glob(os.path.join(folder, f"83AC5FCA_0_{binding}_p*"))[0], kind, "r")
    return texels.reshape(height, width, channels)


def check_captured_mask(ours, folder):
    """Every 4th pixel of the captured scene, 960x540, of dark industry in the rain: drops, sparks and a glowing gun are its transparents"""
    pick = lambda *what: np.array(load_capture(folder, *what)[2::4, 2::4])
    depth, opaque, scene, velocity = pick("srv3", np.float32, 1), pick("srv4", np.float16, 4), pick("srv2_space1", np.float16, 4), pick("srv1_space1", np.float16, 2)
    size = (depth.shape[1], depth.shape[0])
    motion = -velocity.astype(F32) * np.array(size, F32)
    options = dict(exposure=2.0, depth=depth[..., 0], motion=motion, size=size)
    mask, reactivity = run_mask(ours, scene[..., :3], opaque[..., :3], **options)
    exposed = [texels[..., :3].astype(np.float64) * 2 for texels in (scene, opaque)]
    expected = np.abs(np.subtract(*(color / (1 + color) for color in exposed))).max(-1) * (depth[..., 0] > 0)
    check("captured: the reactivity is the scenes' difference", np.abs(reactivity - expected).max() < 1e-4)
    share = (mask > 0).mean()
    # The glow in the gun
    gun = (mask[360:450, 720:840] > 0).mean()
    check("captured: a small part is reactive, the gun's glow in it", 0.0005 < share < 0.02 and gun > 0.01 and np.array_equal(mask > 0, expected >= F32(0.2)), f"{share:.2%} of the image")
    again = run_mask(ours, scene[..., :3], opaque[..., :3], previous=np.round(reactivity * 255) / 255, **options)[0]
    check("captured: a frame later, all of it at rest, none of it is", (again > 0).mean() < 0.0002, f"{(again > 0).mean():.3%} of the image")


# ---- The exposure and the output ----

def check_exposure(ours):
    shader = ours["exposure_cs"]

    def run(automatic, parms, user=1.0):
        buffers = {CBUFFER: np.array(parms, F32).tobytes(), SETTINGS: shader.pack(SETTINGS, {"Exposure": user})}
        return shader.run(1, buffers, {0: image(np.full((2, 2), automatic))}, [np.uint32(0)] * 3)["image"][0, 0]

    check("the exposure: the post process' automatic one, times its scale and the user's", run(2.0, [1, 0, 0, 0]) == 2 and run(2.0, [0.5, 9, 9, 0]) == 1 and run(2.0, [1, 0, 0, 0], 1.5) == 3)
    check("the constants' exposure in its place", run(2.0, [1, 0, 0, 7]) == 7 and run(np.nan, [1, 0, 0, 7]) == 7)
    odd = [run(value, [1, 0, 0, 0]) for value in (0.0, np.inf, np.nan, -1.0)] + [run(2.0, [1, 0, 0, 0], 0.0)]
    check("it is never 0, negative, infinite or NaN", all(np.isfinite(value) and value > 0 for value in odd), str(odd))


def check_output(ours):
    color = np.random.default_rng(7).random((HEIGHT, WIDTH, 3)) ** 4 * 1254
    clean = color.astype(F32).copy()
    color[1, 1], color[2, 2], color[3, 3], color[4, 4], color[5, 5] = -3.0, np.nan, np.inf, -np.inf, [np.nan, 5.0, -1.0]
    made = ours["output_cs"].run(COUNT, {}, {0: image(color)}, IDS)["image"].reshape(HEIGHT, WIDTH, 4)
    odd = made[[1, 2, 3, 4, 5], [1, 2, 3, 4, 5], :3]
    check("the output: finite, not negative, an alpha of 1", np.isfinite(made).all() and made.min() >= 0 and (made[..., 3] == 1).all() and np.array_equal(odd, [[0] * 3, [0] * 3, [64512] * 3, [0] * 3, [0, 5, 0]]))
    untouched = np.ones((HEIGHT, WIDTH), bool)
    untouched[[1, 2, 3, 4, 5], [1, 2, 3, 4, 5]] = False
    check("the output: all else is the upscaler's", np.array_equal(made[untouched][:, :3], clean[untouched]))


def check_scene(ours):
    """The scene before the depth of field and the upscaler, in its place: what isn't written is NaN here"""
    texels = np.full((HEIGHT, WIDTH, 4), F32(0.3))
    good = [[0, 0, 0], [0.5, 2, 300], [64512, 1, 0], [-0.0, 6e-8, 1]]
    bad = [[-0.1, 0.2, 3], [1, -6e-8, 1], [1, 2, -3], [np.nan, 1, 2], [1, np.nan, 2], [1, 2, np.nan], [np.inf, 1, -np.inf], [65024, 0, 1]]
    clean = [[0, 0.2, 3, 1], [1, 0, 1, 1], [1, 2, 0, 1], [0, 1, 2, 1], [1, 0, 2, 1], [1, 2, 0, 1], [64512, 1, 0, 1], [64512, 0, 1, 1]]
    end = len(good) + len(bad)
    texels.reshape(-1, 4)[:end, :3] = np.asarray(good + bad, F32)
    written = ours["scene_cs"].run(COUNT, {}, {UAV: Spirv.Texture(texels)}, IDS).get(("image", UAV), np.full((COUNT, 4), np.nan))
    check("the scene in its place: pixels in the format's range aren't written", np.isnan(written[:len(good)]).all() and np.isnan(written[end:]).all())
    check("the scene in its place: negative and NaN give 0, infinity the largest, alpha 1", np.array_equal(written[len(good):end], np.asarray(clean, F32)), str(written[len(good):end].tolist()))


def check_negative_taa(ours, games):
    """The game's TAA takes a negative color below -2.1 for white, and it builds up in the history: why the scene is cleaned in front of it too"""
    velocity, depth = np.zeros((HEIGHT, WIDTH, 2)), np.full((HEIGHT, WIDTH), 0.01)
    negative = expand(np.full((HEIGHT, WIDTH, 3), -3.0))
    clean = ours["scene_cs"].run(COUNT, {}, {UAV: Spirv.Texture(negative)}, IDS)["image", UAV].reshape(HEIGHT, WIDTH, 4)
    for taa, game in games.items():
        made = []
        for scene in (negative, clean):
            history = np.zeros((HEIGHT, WIDTH, 3), F32)
            for _ in range(8):
                history = run_game(game, taa, get_constants(), depth, velocity, Spirv.Texture(scene.astype(F32)), image(history))["image", (1, TAAS[taa][2])][:, :3].reshape(HEIGHT, WIDTH, 3)
            made.append(history)
        check(f"a negative scene stays black after 8 frames of {taa} once it's cleaned", (made[1] == 0).all() and made[0].min() > 0.5, f"{made[0].min():.2f} without")


def check_negative_mask(ours):
    """What blending leaves in 16 bit is black for the mask, also where the exposure takes it to the curve's pole"""
    black, negative = np.zeros((HEIGHT, WIDTH, 3)), np.full((HEIGHT, WIDTH, 3), -0.25)
    negative[:, ::2] = [-0.2, -3.0, 0.0]
    for exposure in (1.0, 4.0):
        for text, scene, opaque in (("scene", negative, black), ("opaque scene", black, negative)):
            check(f"a negative {text} is black for the mask, exposure {exposure:.0f}", all((made == 0).all() for made in run_mask(ours, scene, opaque, exposure)))
        for text, before, after in (("before", negative, black), ("after", black, negative)):
            check(f"and {text} the depth of field, exposure {exposure:.0f}", all((made == 0).all() for made in run_mask(ours, black, black, exposure, before=before, after=after)))


# ---- The C++ side, and all of it ----

def read_weights(captures, output):
    with open(os.path.join(captures, "filter_weights_36_frames.json")) as file:
        rows = json.load(file)["rows"]
    frames = {}
    for row in rows:
        frame, register, values = re.match(r"f(\d+) c(\d+): (.*?) \|", row).groups()
        frames.setdefault(int(frame), {})[int(register)] = values.split()
    path = os.path.join(output, "weights.txt")
    with open(path, "w") as file:
        for _, registers in sorted(frames.items()):
            file.write(" ".join(registers[3] + registers[4] + registers[5][:1]) + "\n")
    return path


def copy_code(output, name, replaced):
    """A check's source with TaaInputs.hpp and Engine.hpp, or with the replacements, each in one of them"""
    os.makedirs(output, exist_ok=True)
    source = shutil.copy(os.path.join(HERE, name), output)
    codes = {}
    for path in HEADERS:
        with open(path, encoding="utf-8") as header:
            codes[os.path.basename(path)] = header.read()
    for old, new in zip(replaced[::2], replaced[1::2]):
        assert sum(code.count(old) for code in codes.values()) == 1, old
        codes = {name: code.replace(old, new) for name, code in codes.items()}
    for name, code in codes.items():
        with open(os.path.join(output, name), "w", encoding="utf-8") as header:  # Next to the source, so before the game's
            header.write(code)
    return source


def run_code(output, source, core, *arguments):
    """Returns what was printed, None if it doesn't build"""
    failed, printed = Native.run(output, [source, os.path.join(LUMA2, "Source", "Core", *core)], *arguments, game="DOOM Eternal")
    if failed is None:
        check(f"{os.path.basename(source)} builds without warnings", False, printed)
        return None
    lines = [line for line in printed.splitlines() if line[:4] in ("ok  ", "FAIL")]
    for line in lines:
        check("C++: " + line[5:], line.startswith("ok"))
    check(f"C++: all checks of {os.path.basename(source)} ran", failed == sum(line.startswith("FAIL") for line in lines) and len(lines) > 10, f"exit code {failed}")
    return printed


def check_code(output, weights, executables, replaced=()):
    run_code(output, copy_code(output, "TaaInputsCheck.cpp", replaced), ("System", "MemoryScan.cpp"), weights, *executables)


def check_camera(output, replaced=()):
    return run_code(output, copy_code(output, "CameraCheck.cpp", replaced), ("Effects", "MotionVectors", "MotionVectorObjects.cpp"))


def check_main(replaced=("", "")):
    """What Main.cpp says a second time"""
    with open(os.path.join(os.path.dirname(HEADERS[0]), "Main.cpp"), encoding="utf-8") as source:
        code = source.read()
    with open(HEADERS[0], encoding="utf-8") as header:
        camera = re.findall(r"/\*inverted_depth\*/ (\w+)", header.read())
    assert not replaced[0] or code.count(replaced[0]) == 1, replaced[0]
    code = code.replace(*replaced) if replaced[0] else code
    options = re.findall(r"\.sr = \{[^}]*\.inverted_depth = (\w+)", code)
    check("Main.cpp: the depth is as inverted for the upscalers and frame generation as the camera's", len(options) == 1 and options == camera, f"{options}, the camera's: {camera}")
    fills = re.findall(r"VELOCITY_FILL_CS\[\] = \{([^}]*)\}", code)
    found = {value.strip()[2:] for value in fills[0].split(",")} if len(fills) == 1 else set()
    check("Main.cpp: the velocity fills are these", found == set(FILLS), str(sorted(found)))


# The constants that both have, by their place among the members
VIEW_MEMBERS = {"projectionmatrixz": 0, "projectionmatrixy": 1, "customviewprojectiondepthrangendc": 7, "customviewprojectiondepthbias": 8, "frustumvectl_x": 9, "frustumvecdirx_x": 12, "frustumvecdiry_x": 15, "globalvieworigin_x": 18, "globalvieworigindeltatoprev_x": 21}
PREVIOUS_MEMBERS = {"prevcenteredworldtowindoww": 3, "prevcenteredworldtowindowx": 4, "prevcenteredworldtowindowy": 5}


def check_offsets(folder, printed):
    """CameraCheck.cpp's offsets against the game's shaders, and what these do with them"""
    ours = {"taa": {}, "fill": {}}
    for view, field, offset in re.findall(r"^offset (\w+) (\w+) (\d+)$", printed or "", re.M):
        ours[view][field] = int(offset)
    for view, shaders, fields in (("taa", TAAS, VIEW_MEMBERS), ("fill", FILLS, VIEW_MEMBERS | PREVIOUS_MEMBERS)):
        for shader in shaders:
            path = os.path.join(folder, f"{shader}.cs.spv")
            reflection = json.loads(tool("spirv-cross", path, "--reflect", check=True).stdout)
            members = reflection["types"][next(buffer["type"] for buffer in reflection["ubos"] if (buffer["set"], buffer["binding"]) == (0, 0))]["members"]
            # The array at the end isn't the game's: its buffer is as large as what is in front of it
            last = members[-2]
            end = last["offset"] + {"float": 4, "uint": 4, "vec4": 16}[last["type"]]
            game = {field: members[place]["offset"] for field, place in fields.items()} | {"size": (end + 15) // 16 * 16}
            check(f"{shader}: the constants are where the struct has them", is_same := ours[view] == game and "array" in members[-1], "" if is_same else f"{ours[view]}, the game: {game}")
            named = os.path.join(folder, "..", "spv_named", f"{shader}.cs.spv")
            if os.path.isfile(named):
                names = json.loads(tool("spirv-cross", named, "--reflect", check=True).stdout)
                check(f"{shader}: the engine's names of them", all(any(len(members) > place and members[place]["name"] == field for members in (kind["members"] for kind in names["types"].values())) for field, place in fields.items()))
    for shader in FILLS:
        code = re.sub(r"\b_\d+\._m", "m", tool("spirv-cross", "-V", os.path.join(folder, f"{shader}.cs.spv"), check=True).stdout)
        vector = lambda first: rf"vec3\(m{first}, m{first + 1}, m{first + 2}\)"
        row = lambda place: rf"dot\((\w+), m{place}\.xyz\) \+ m{place}\.w"
        steps = (rf"\({vector(9)} \+ \({vector(12)} \* \w+\.x\)\) \+ \({vector(15)} \* \w+\.y\)", rf"{vector(21)} \+ \(\w+ \* \w+\)", r"m0\.w / \(.* \+ m0\.z\)", rf"1\.0 / \({row(3)}\)", rf"vec2\({row(4)}, {row(5)}\)")
        missing = [step for step in steps if not re.search(step, code)]
        check(f"{shader}: its formula is the one of CameraCheck.cpp", not missing, ", ".join(missing))


SHADER_MUTATIONS = {
    "motion vectors that aren't turned around": ("motion = -VelocityMap", "motion = VelocityMap"),
    "motion vectors in UV": ("Load(int3(pixel, 0)) * RenderSize;", "Load(int3(pixel, 0));"),
    "motion vectors in the output's pixels": ("Load(int3(pixel, 0)) * RenderSize;", "Load(int3(pixel, 0)) * TexSize.xy;"),
    "the blur's depth at the output's pixels": ("DepthMap.SampleLevel(PointSampler, (pixel + 0.5) * TexSize.zw, 0.0)", "DepthMap.Load(int3(pixel, 0))"),
    "filtered depth for the blur": ("DepthMap.SampleLevel(PointSampler", "DepthMap.SampleLevel(LinearSampler"),
    "the blur's neighbors a rendered pixel away": ("closest.xy * TexSize.zw", "closest.xy / RenderSize"),
    "the mask's border at the output's size": ("int2(RenderSize) - 1", "int2(TexSize.xy) - 1"),
    "the plain upscale in the corner": ("(id.xy + 0.5) * TexSize.zw", "(id.xy + 0.5) / RenderSize"),
    "the plain upscale half a pixel off": ("(id.xy + 0.5) * TexSize.zw", "id.xy * TexSize.zw"),
    "the plain upscale without a filter": ("SmallScene.SampleLevel(LinearSampler", "SmallScene.SampleLevel(PointSampler"),
    "the plain upscale as it is": ("GetOutput(SmallScene.SampleLevel(LinearSampler, (id.xy + 0.5) * TexSize.zw, 0.0))", "float4(SmallScene.SampleLevel(LinearSampler, (id.xy + 0.5) * TexSize.zw, 0.0), 1.0)"),
    "NaN in the motion vectors": ("all(abs(motion) < 65504.0) ? motion : 0.0", "motion"),
    "the farthest neighbor": ("depth < closest.z ? float3", "depth > closest.z ? float3"),
    "the last of equal neighbors": ("depth < closest.z ? float3", "depth <= closest.z ? float3"),
    "a neighbor left out": ("int2(-1, 1), int2(1, 1)}", "int2(-1, 1), int2(-1, 1)}"),
    "the image's border": ("(isInside ? DepthMap", "(true ? DepthMap"),
    "the weapon's depth range": ("closest.z < DepthBias.x ? DepthBias.y : 0.0", "0.0"),
    "the longest blur": ("saturate(MotionBlurParms.w * rsqrt", "(MotionBlurParms.w * rsqrt"),
    "the blur's scale": ("length(velocity * MotionBlurParms.xy)", "length(velocity)"),
    "the mask without the exposure": ("b *= ExposureMap", "b *= 1.0; //"),
    "the mask in the sky": ("DepthMap.Load(texel) <= 0.0 ? 0.0 : ", ""),
    "all of static glass": ("changed ? mask : 0.0", "mask"),
    "the mask against the motion": ("pixel + 0.5 + MotionVectorMap", "pixel + 0.5 - MotionVectorMap"),
    "only the new reactivity": ("strongest = max(reactivity, PreviousReactivityMap.Load(int3(previous, 0)));", ""),
    "the change against the pixel alone": ("clamp(previous + int2(x, y), 0, last)", "previous"),
    "a mask up to 1": ("? 0.9 : 0.0) : min(strongest, 0.9)", "? 1.0 : 0.0) : strongest"),
    "the blur as a transparent": ("if (HasBlurLayers > 0.0)", "if (HasBlurLayers > 1.0)"),
    "no glass in front of the blur": ("max(GetDifference(BeforeBlurMap.Load(texel), opaque), GetDifference(scene, AfterBlurMap.Load(texel)))", "GetDifference(BeforeBlurMap.Load(texel), opaque)"),
    "no glass behind the blur": ("max(GetDifference(BeforeBlurMap.Load(texel), opaque), GetDifference(scene, AfterBlurMap.Load(texel)))", "GetDifference(scene, AfterBlurMap.Load(texel))"),
    "the constants' exposure ignored": ("ToneMapParms.w != 0.0 ? ToneMapParms.w : ", ""),
    "the scene's scale ignored": (" * ToneMapParms.x * LumaSettings", " * LumaSettings"),
    "the user's exposure ignored": (" * LumaSettings.GameSettings.Exposure", " * max(LumaSettings.GameSettings.Exposure, 100.0) / 100.0"),
    "an exposure of 0": ("clamp(exposure, 1e-5, 65504.0)", "exposure"),
    "negative output": ("color >= 0.0 ? min(color, 64512.0) : 0.0", "min(color, 64512.0)"),
    "infinite output": ("min(color, 64512.0)", "color"),
    "the output's alpha": ("64512.0) : 0.0, 1.0)", "64512.0) : 0.0, 0.0)"),
    "a negative scene in the mask": ("   a = max(0.0, a);\n", ""),
    "a negative opaque scene in the mask": ("   b = max(0.0, b);\n", ""),
    "the scene in its place left as it is": ("if (!all(color == clean.rgb))", "if (false)"),
    "the scene in its place without its NaN": ("if (!all(color == clean.rgb))", "if (any(color < clean.rgb) || any(color > clean.rgb))"),
    "the scene in its place cleaned only where all of it is broken": ("if (!all(color == clean.rgb))", "if (!any(color == clean.rgb))"),
    "all of the scene in its place written": ("if (!all(color == clean.rgb))", "if (true)"),
}
CODE_MUTATIONS = {
    "x and y swapped": ("return {Luma::Effects::SR::HaltonSequence(phase, 3), -Luma::Effects::SR::HaltonSequence(phase, 2)};", "return {Luma::Effects::SR::HaltonSequence(phase, 2), -Luma::Effects::SR::HaltonSequence(phase, 3)};"),
    "y up": ("-Luma::Effects::SR::HaltonSequence(phase, 2)};", "Luma::Effects::SR::HaltonSequence(phase, 2)};"),
    "x turned around": ("return {Luma::Effects::SR::HaltonSequence(phase, 3), -", "return {-Luma::Effects::SR::HaltonSequence(phase, 3), -"),
    "the kernel's y turned around": ("float(i / 3) - 1.f + jitter.y", "float(i / 3) - 1.f - jitter.y"),
    "another kernel's radius": ("* 2.f / 1.5f", "* 2.f / 1.6f"),
    "a loose tolerance": ("TOLERANCE = 1e-3f", "TOLERANCE = 0.2f"),
    "the kernel's outer part": ("12.f * x * x - 20.f * x", "12.f * x * x - 19.f * x"),
    "the last weight ignored": ("view.filter_weights_2.x}", "0.f}"),
    "near and far swapped": (".near_plane = row.w / row.z, .far_plane = row.w / (1.f + row.z)", ".near_plane = row.w / (1.f + row.z), .far_plane = row.w / row.z"),
    "half the field of view": ("2.f * std::atan", "std::atan"),
    "the frame's own exposure": ("entries[0].frame == frame && !IsHistoryLost(entries[1].frame, frame) ? entries[1]", "false ? entries[1]"),
    "an old exposure": ("return IsHistoryLost(entry.frame, frame) ? std::nullopt : ", "return "),
    "an exposure whose image is gone": ("entry.frame != 0 && is_gone(entry.exposure)", "entry.frame == 1 && is_gone(entry.exposure)"),
    "a history that is never lost": ("frame - last_frame > MAX_FRAME_GAP", "frame - last_frame > 1000"),
    "a later history": ("(frame > last_frame && ", "(true && "),
    "a fallback that keeps the history": ("last_frame = fallback == SrFallback::None ? frame : 0;", "last_frame = fallback == SrFallback::None ? frame : last_frame.load();"),
    "another size that keeps the history": ("   {\n      last_frame = 0;\n   }", "   {\n   }"),
    "a scaled frame for the upscaler": ("if (!state.has_expected_size)", "if (false)"),
    "a frame without its jitter": ("if (!state.has_jitter)", "if (false)"),
    "a frame without its images": ("state.has_inputs ? SrFallback::None : SrFallback::Inputs", "SrFallback::None"),
    "the width alone": ("scene.x != expected.x || scene.y != expected.y", "scene.x != expected.x"),
    "the height alone": ("scene.x != expected.x || scene.y != expected.y", "scene.y != expected.y"),
    "back at once": ("return full_frames >= wait;", "return true;"),
    "back soon without the hold": ("wait = !is_held ? FREE_FRAMES : (", "wait = !is_held && false ? FREE_FRAMES : ("),
    "a wait that never grows": ("std::min(wait * 2, FREE_FRAMES)", "HELD_FRAMES"),
    "a wait that stays long": ("std::min(wait * 2, FREE_FRAMES) : HELD_FRAMES", "std::min(wait * 2, FREE_FRAMES) : std::max(wait * 2, HELD_FRAMES)"),
    "the engine held without an upscaler": ("return holds_full_size && is_free", "return (holds_full_size || true) && is_free"),
    "NVIDIA DLSS's limits held": ("return holds_full_size && is_free", "return holds_full_size && (is_free || true)"),
    "the engine never held": ("? 1.f : minimum", "? 0.f : minimum"),
    "a change of the scale as the engine's own": ("         if (is_following)", "         if (false)"),
    "a long wait after a change of the scale": ("      wait = 0;\n      full_frames = FREE_FRAMES;\n", ""),
    "an engine that may take forever": ("settling -= settling > 0;", ""),
    "a scene that is small on both sides alone": ("scene.x < target.x || scene.y < target.y", "scene.x < target.x && scene.y < target.y"),
    "the weapon's depth range without a TAA": ("full.weapon_depth_bias = view.depth_range_bias.y;", ""),
    "the size cut off": ("* scale + 0.5f", "* scale"),
    "the width for both sides": ("{get(output.x), get(output.y)}", "{get(output.x), get(output.x)}"),
    "a scale without the hooks": ("state.is_available && ", ""),
    "a scale without Luma": ("state.is_enabled && ", ""),
    "a scale without an upscaler": ("state.is_upscaling && ", ""),
    "a scale without the TAA": (" && state.has_taa &&", " &&"),
    "a scale that isn't held": (" && !state.is_held ?", " ?"),
    "a setting below 50%": ("MIN_RENDER_SCALE = 0.5f", "MIN_RENDER_SCALE = 0.33f"),
    "an engine that always follows": ("is_following = is_other && settling > 0;", "is_following = is_other;"),
    "an engine that follows with its size": ("is_following = is_other && settling > 0;", "is_following = settling > 0;"),
    "a hold a frame late": ("failed_frames >= FAILED_FRAMES", "failed_frames > FAILED_FRAMES"),
    "a hold by failures apart": ("failed_frames = drew ? 0 : failed_frames + counts;", "failed_frames += !drew && counts;"),
    "a hold while the engine follows": ("fallback != SrFallback::Scaled || !is_following", "true || is_following"),
    "no hold after a frame that followed": ("fallback != SrFallback::Scaled || !is_following", "!is_following"),
    "a hold with another reason": ("         reason = fallback;", "         reason = SrFallback::Failed;"),
    "a hold that ends at once": ("drawn_frames >= needed_frames", "drawn_frames >= 1"),
    "a hold that ends by frames apart": ("drawn_frames = drew ? drawn_frames + 1 : 0;", "drawn_frames += drew;"),
    "a hold that never grows": ("needed_frames * 2, MIN", "needed_frames, MIN"),
    "a hold without a limit": ("MIN_DRAWN_FRAMES, MAX_DRAWN_FRAMES)", "MIN_DRAWN_FRAMES, UINT32_MAX)"),
    "a hold that stays long": ("      if (drawn_frames >= STABLE_FRAMES)\n         needed_frames = 0;\n", ""),
    "a hold that is short again too soon": ("drawn_frames >= STABLE_FRAMES", "drawn_frames >= 60"),
    "a hold by frames at the other size": ("if (is_scaled == IsHeld())", "if (false)"),
    "a hold that outlives the setting": ("current.scale == choice.scale && ", ""),
    "a hold that outlives the upscaler": ("current.upscaler == choice.upscaler && ", ""),
    "a hold that outlives the output's size": (" && current.output == choice.output", ""),
    "a length that outlives the choice": ("      *this = {};\n", "      reason = SrFallback::None;\n      failed_frames = drawn_frames = 0;\n"),
    "the engine asked at every present": ("asked.exchange(scale) != scale", "asked.exchange(scale) >= 0.f"),
    "the game's own DLSS at Luma's size": ("scale >= 1.f || !IsLumas()", "scale >= 1.f"),
    "Luma's ratio with the game's own DLSS": ("      if (!IsLumas())\n         return std::nullopt;", "      if (!code.base[0])\n         return std::nullopt;"),
    "the ratio the other way around": ("float(output.x) / float(base.x)", "float(base.x) / float(output.x)"),
    "the output's size changed": ("std::atomic_ref(*code.base[0]).store", "std::atomic_ref(*code.output[0]).store"),
    "any operands": ("return is_consistent ?", "return is_consistent || true ?"),
    "another variable for the height": ("GetOperand<int32_t>(update, 0x7E)}", "GetOperand<int32_t>(update, 0x7E) + 1}"),
    "another function called": (" && GetOperand<std::byte>(refresh, 0x17) == update", ""),
    "the mip bias of the scale alone": ("std::log2(*ratio) - 1.f : 0.f", "std::log2(*ratio) : 0.f"),
    "the mip bias turned around": ("std::log2(*ratio) - 1.f : 0.f", "-std::log2(*ratio) - 1.f : 0.f"),
    "a mip bias at 100%": ("std::log2(*ratio) - 1.f : 0.f", "std::log2(*ratio) - 1.f : -1.f"),
    "a mip bias in place of the player's": ("players = variable.fetch_add(offset)", "players = variable.exchange(offset)"),
    "a mip bias that adds up": ("   variable.compare_exchange_strong(lumas, players);\n", "   (void)lumas;\n"),
    "a mip bias that undoes the console": ("variable.compare_exchange_strong(lumas, players);", "variable.store(players + 0.f * lumas);"),
    "a mip bias that isn't a number": (" && std::isfinite(*value) ?", " ?"),
    "a mip bias at any address": ("% alignof(float) == 0 && IsVariable(value)", "% alignof(float) == 0"),
    "another variable for the mip bias": ("GetOperand<std::byte*>(update, 0xF7)", "GetOperand<std::byte*>(update, 0x4C)"),
    "a bloom level off": ("return 1 + i / BloomCode::LEVEL_TARGETS;", "return i / BloomCode::LEVEL_TARGETS;"),
    "a bloom without its last level": ("PYRAMID_TARGETS = 6 * LEVEL_TARGETS", "PYRAMID_TARGETS = 5 * LEVEL_TARGETS"),
    "a bloom without its last targets": ("i < BloomCode::PYRAMID_TARGETS", "i < BloomCode::PYRAMID_TARGETS - 1"),
    "the bloom's second targets at the base size": ("i < BloomCode::SHARED_TARGETS", "i < 0u * BloomCode::SHARED_TARGETS"),
    "the bloom's second targets a level off": ("return 3 + i;", "return 2 + i;"),
    "lens flares at the base size": ("if (*code.lens_flares == target)", "if (false)"),
    "lens flares a level off": ("      return 2;\n", "      return 3;\n"),
    "the refraction's history at the base size": ("i < BloomCode::REFRACTION_TARGETS", "i < BloomCode::REFRACTION_TARGETS - 1"),
    "the refraction's history before it's there": ("*code.refraction && i <", "i <"),
    "a bloom without a pixel": ("std::max(output.x >> *shift, 1u), std::max(output.y >> *shift, 1u)", "output.x >> *shift, output.y >> *shift"),
    "Luma's bloom with the game's own DLSS": ("size = scale.GetRatio() ?", "size = scale.GetRatio() || true ?"),
    "a bloom that stays Luma's": ("      size = scale.GetRatio() ? Luma::Math::uint2{uint32_t(output[0]), uint32_t(output[1])} : Luma::Math::uint2{};", "      if (scale.GetRatio())\n         size = Luma::Math::uint2{uint32_t(output[0]), uint32_t(output[1])};"),
    "the bloom's width for both sides": ("uint32_t(output[0]), uint32_t(output[1])}", "uint32_t(output[0]), uint32_t(output[0])}"),
    "any operands for the bloom": ("return is_consistent && are_variables ?", "return (is_consistent || true) && are_variables ?"),
    "a bloom in any function's targets": ("is_operand(compare_images, 0x321, code.pyramid) && ", ""),
    "a call of any function for the bloom": (" && is_operand(compare_images, 0xAEF, compare_target)", ""),
    "another offset of the refraction's history": ("std::memcmp(resize_images + 0x33A, &BloomCode::REFRACTION_OFFSET, sizeof(uint32_t)) == 0 && ", ""),
}
CAMERA_MUTATIONS = {
    "up is down": ("combine(0.0, 0.0, -0.5)", "combine(0.0, 0.0, 0.5)"),
    "right is left": ("{combine(0.0, 0.5, 0.0)", "{combine(0.0, -0.5, 0.0)"),
    "the corner for the center": ("combine(1.0, 0.5, 0.5)", "combine(1.0, 0.0, 0.0)"),
    "the origin turned around": ("= -dot(of[axis], origin) / length_squared", "= dot(of[axis], origin) / length_squared"),
    "no origin": ("= -dot(of[axis], origin) / length_squared", "= 0.0 * dot(of[axis], origin)"),
    "the motion turned around": ("0.0, view.origin_delta[0], view.origin_delta[1], view.origin_delta[2], 1.0}}", "0.0, -view.origin_delta[0], -view.origin_delta[1], -view.origin_delta[2], 1.0}}"),
    "no motion": ("0.0, view.origin_delta[0], view.origin_delta[1], view.origin_delta[2], 1.0}}", "0.0, 0.0, 0.0, 0.0, 1.0}}"),
    "a motion in floats next to the origin": ("0.0, view.origin_delta[0],", "0.0, view.view_origin[0] - (view.view_origin[0] - view.origin_delta[0]),"),
    "the last frame's motion": ("0.0, view.origin_delta[0], view.origin_delta[1], view.origin_delta[2], 1.0}}", "0.0, last->origin_delta[0], last->origin_delta[1], last->origin_delta[2], 1.0}}"),
    "axes that aren't by their length": ("of[axis][row] / length_squared", "of[axis][row]"),
    "the view for column vectors": ("view_projection.m.data(), /*row_vectors*/ true", "view_projection.m.data(), /*row_vectors*/ false"),
    "the view transposed": ("view_projection.m.data(), /*row_vectors*/ true", "view_projection.GetTransposed().m.data(), /*row_vectors*/ true"),
    "the reprojection transposed": ("= clip_to_offset * offset_to_last * get_view_projection(*last_axes, {});", "= (clip_to_offset * offset_to_last * get_view_projection(*last_axes, {})).GetTransposed();"),
    "the reprojection in another order": ("= clip_to_offset * offset_to_last * get_view_projection(*last_axes, {});", "= get_view_projection(*last_axes, {}) * offset_to_last * clip_to_offset;"),
    "this frame and the last one swapped": ("= clip_to_offset * offset_to_last * get_view_projection(*last_axes, {});", "= (clip_to_offset * offset_to_last * get_view_projection(*last_axes, {})).GetInverted();"),
    "this frame's rotation for the last one": ("= clip_to_offset * offset_to_last * get_view_projection(*last_axes, {});", "= clip_to_offset * offset_to_last * get_view_projection(*axes, {});"),
    "the origin twice": ("= clip_to_offset * offset_to_last * get_view_projection(*last_axes, {});", "= clip_to_offset * offset_to_last * get_view_projection(*last_axes, {last->view_origin[0], last->view_origin[1], last->view_origin[2]});"),
    "the way back isn't": ("std::ranges::transform(clip_to_prev_clip.GetInverted().m, ", "std::ranges::transform(clip_to_prev_clip.m, "),
    "the depth not inverted": ("/*inverted_depth*/ true)", "/*inverted_depth*/ false)"),
    "the planes swapped": ("depth_a = 1.0 + view.projection_matrix_z.z, depth_b = -double(view.projection_matrix_z.w)", "depth_a = -double(view.projection_matrix_z.z), depth_b = view.projection_matrix_z.w"),
    "a depth without its far plane": ("depth_a = 1.0 + view.projection_matrix_z.z", "depth_a = 0.0 * view.projection_matrix_z.z"),
    "a depth without its near plane": ("(row == 3 ? depth_b : 0.0);", "0.0;"),
    "a broken projection": ("FindProjection(view) ? find_axes(view) : std::nullopt", "find_axes(view)"),
    "a skewed frustum": ("return are_axes && is_projections", "return (are_axes || is_projections) && is_projections"),
    "another field of view": ("return are_axes && is_projections", "return (are_axes || is_projections) && are_axes"),
    "a frustum at any depth": (" && std::abs(get_length(axes[2]) - 1.0) < TOLERANCE;", ";"),
    "a broken last view that refuses the camera": ("   if (!last_axes)\n      return camera;", "   if (!last_axes)\n      return last ? std::nullopt : camera;"),
    "no camera in the first frame": ("   if (!last_axes)\n      return camera;", "   if (!last_axes)\n      return last ? camera : std::nullopt;"),
    "an endless motion": ("is_finite(moved.clip_to_prev_clip) && is_finite(moved.prev_clip_to_clip) ?", "true ?"),
    "an endless motion that refuses the camera": ("is_finite(moved.prev_clip_to_clip) ? moved : camera;", "is_finite(moved.prev_clip_to_clip) ? std::optional(moved) : std::nullopt;"),
    "a last view from any time": ("IsHistoryLost(last.frame, current.frame) || (last.phase", "(last.phase"),
    "a skipped frame that only turned": ("*current.phase != (*last.phase + 1) % JITTER_PHASES", "false"),
    "a phase that never starts over": ("(*last.phase + 1) % JITTER_PHASES", "*last.phase + 1"),
    "a phase that has to be known": ("(last.phase && current.phase && *current.phase !=", "(!last.phase || !current.phase || *current.phase !="),
    "a teleport": ("<= tolerance)) // False for NaN", "<= 1e9 + tolerance))"),
    "NaN in the origin": ("if (!(std::abs(from + delta - to) <= tolerance))", "if (std::abs(from + delta - to) > tolerance)"),
    "the motion to the last frame": ("std::abs(from + delta - to)", "std::abs(from - delta - to)"),
    "no motion in the origins": ("std::abs(from + delta - to)", "std::abs(from - to)"),
    "the last frame's motion in the origins": ("delta = current.view.origin_delta[axis]", "delta = last.view.origin_delta[axis]"),
    "no tolerance for floats": ("tolerance = 2.0 *", "tolerance = 0.0 *"),
    "two axes alone": ("for (size_t axis = 0; axis < 3; axis++)\n   {\n      const double from", "for (size_t axis = 0; axis < 2; axis++)\n   {\n      const double from"),
}

MAIN_MUTATIONS = {
    "another depth for the upscalers": (".inverted_depth = true", ".inverted_depth = false"),
    "another velocity fill": ("VELOCITY_FILL_CS[] = {0xF5FCEACE, 0x1FEE4474}", "VELOCITY_FILL_CS[] = {0xF5FCEACE}"),
}


def check_shaders(ours, games, no_taa, captures):
    check_inputs(ours, games)
    check_render_scale(ours, no_taa)
    check_direction(ours, games)
    check_mask(ours, games)
    check_captured_mask(ours, captures)
    check_exposure(ours)
    check_output(ours)
    check_scene(ours)
    check_negative_mask(ours)


def take():
    taken = results[:]
    results.clear()
    return taken


def run_shader_mutation(text, replaced, games, no_taa, captures):
    with tempfile.TemporaryDirectory() as output:
        with open(os.path.join(GAME, FILE), encoding="utf-8") as source:
            code = source.read()
        assert code.count(replaced[0]) == 1, text
        with open(os.path.join(output, FILE), "w", encoding="utf-8") as target:
            target.write(code.replace(*replaced))
        check_shaders(compile_ours(output, output, (0,)), games, no_taa, captures)
    return take()


def run_code_mutation(replaced, weights, executables):
    with tempfile.TemporaryDirectory() as output:
        check_code(output, weights, executables, replaced)
    return take()


def run_camera_mutation(replaced):
    with tempfile.TemporaryDirectory() as output:
        check_camera(output, replaced)
    return take()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("spirv")
    parser.add_argument("captures")
    parser.add_argument("--mutations", action="store_true")
    parser.add_argument("--game", help="the game's folder, for the code that finds the engine's functions in its executables")
    parser.add_argument("--quiet", action="store_true", help="only what fails")
    arguments = parser.parse_args()
    failures = []
    executables = []
    for name in EXECUTABLES:
        path = os.path.join(arguments.game or "", name)
        if arguments.game and os.path.isfile(path):
            executables.append(path)
        else:
            print(f"skipped: Engine.hpp in {name}, which isn't there (--game)")
    with tempfile.TemporaryDirectory() as output:
        weights = read_weights(arguments.captures, output)
        games = {taa: flatten(os.path.join(arguments.spirv, f"{taa}.cs.spv"), os.path.join(output, taa)) for taa in TAAS}
        no_taa = flatten(os.path.join(arguments.spirv, f"{NO_TAA}.cs.spv"), os.path.join(output, NO_TAA))
        ours = compile_ours(GAME, output)
        check_shaders(ours, games, no_taa, arguments.captures)
        check_return(games)
        check_negative_taa(ours, games)
        check_code(os.path.join(output, "code"), weights, executables)
        check_offsets(arguments.spirv, check_camera(os.path.join(output, "camera")))
        check_main()
        taken = take()
        for passed, name, detail in taken:
            if not passed or not arguments.quiet:
                print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
            failures += [] if passed else [name]
        print(f"{len(taken)} checks, {len(failures)} failures")
        if arguments.mutations and not failures:
            with concurrent.futures.ProcessPoolExecutor(6) as pool:
                jobs = {text: pool.submit(run_shader_mutation, text, replaced, games, no_taa, arguments.captures) for text, replaced in SHADER_MUTATIONS.items()}
                jobs |= {text: pool.submit(run_code_mutation, replaced, weights, executables) for text, replaced in CODE_MUTATIONS.items()}
                jobs |= {text: pool.submit(run_camera_mutation, replaced) for text, replaced in CAMERA_MUTATIONS.items()}
                for text, replaced in MAIN_MUTATIONS.items():
                    check_main(replaced)
                    jobs[text] = concurrent.futures.Future()
                    jobs[text].set_result(take())
                for text, job in jobs.items():
                    caught = [name for passed, name, _ in job.result() if not passed]
                    built = not any("builds without" in name for name in caught)
                    print(f"{'ok  ' if caught and built else 'FAIL'} mutation, {text}: {len(caught)} checks fail{', first: ' + caught[0] if caught else ''}")
                    failures += [] if caught and built else [text]
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
