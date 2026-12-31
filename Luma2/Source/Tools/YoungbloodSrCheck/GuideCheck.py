"""Wolfenstein: Youngblood: the composite with traced reflections and the guides of DLSS Ray Reconstruction against the game's own composite, on the CPU
(see ../DoomToneCheck/Spirv.py). Random images and constants. No game and no GPU.

    python GuideCheck.py <folder of the game's "<hash>.<stage>.spv"> [--shaders <another folder of the mod's shaders>]

VULKAN_SDK: for dxc and the SPIR-V tools."""
import argparse
import os
import re
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Spirv  # noqa: E402

F32 = np.float32


def reverse_bits(value):
    value = np.asarray(value).astype(np.uint32)
    for shift, mask in ((1, 0x55555555), (2, 0x33333333), (4, 0x0F0F0F0F), (8, 0x00FF00FF), (16, 0x0000FFFF)):
        value = (value >> np.uint32(shift)) & np.uint32(mask) | (value & np.uint32(mask)) << np.uint32(shift)
    return value


Spirv.UNARY.setdefault(204, reverse_bits)
Spirv.BINARY.setdefault(135, lambda a, b: np.trunc(np.asarray(a) / b).astype(np.int32))  # SDiv
Spirv.BINARY.setdefault(138, np.fmod)  # SRem
Spirv.BINARY.setdefault(139, np.mod)  # SMod
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "Wolfenstein Youngblood", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
TOOLS = os.path.join(os.environ["VULKAN_SDK"], "Bin")
OUTLINES = "3A8EB794"  # The game's pre-TAA composite
COMPOSITE = "926CEA19"
GAME_ON, LUMA_ON = 1, 100  # The first of ssrparms2: the game's, which Luma's own blur leaves as it is, and Main.cpp's with Ray Reconstruction
GAME_BLUR = -100  # Without Improve Ray Tracing
ALL_PIXELS, TRACED_PIXELS = 200, 201  # RT Filter's, only in the development build
CBUFFER, SAMPLER, UAV = 48, 64, 96  # Where Core moves its own shaders' b0, s0 and u0 (Compiler::OWN_SPIRV_*_SHIFT)
BUILDS = [{"DEVELOPMENT": 0, "TEST": 0}, {"DEVELOPMENT": 0, "TEST": 1}, {"DEVELOPMENT": 1, "TEST": 1, "CPU_DEVELOPMENT": 1}]
WIDTH, HEIGHT = 96, 64
SCENE = 0.5  # Its scale, in the top left
NO_HIT = 65504
failures = []


def check(name, passed, detail=""):
    print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
    if not passed:
        failures.append(name)


# ---- Shaders ----

class Volume(Spirv.Texture):
    """Slices x height x width x 4"""

    def __init__(self, texels):
        super().__init__(texels[0])
        self.slices = [Spirv.Texture(texel) for texel in texels]

    def sample3(self, u, v, w):
        u, v, w = np.broadcast_arrays(u, v, w)
        z = np.clip(np.nan_to_num(w.astype(np.float64)) * len(self.slices) - 0.5, 0, len(self.slices) - 1)
        first = np.minimum(np.floor(z).astype(int), len(self.slices) - 2)
        texels = np.stack([texture.sample(u, v) for texture in self.slices])
        pixels = np.arange(texels.shape[1])
        blend = (z - first)[:, None].astype(F32)
        return texels[first, pixels] * (1 - blend) + texels[first + 1, pixels] * blend


class Shader(Spirv.Shader):
    """Also with group shared memory of scalars, volumes and reads of the images it writes"""

    def __init__(self, path):
        super().__init__(path)
        self.variables = {variable: kind for variable, kind in self.variables.items() if kind[1] != 9}  # Push constants, which the game's shaders here don't read
        for variable, (pointer, storage) in self.variables.items():
            array = self.types[pointer][1][1]
            if storage == 4 and self.types[array][0] == 22:  # One scalar, as an array of one
                self.constants["one"] = 1
                self.types["array", array] = (28, (array, "one"))
                self.types["pointer", array] = (32, (4, ("array", array)))
                self.variables[variable] = (("pointer", array), 4)
                array = "array", array
            if storage == 4 and self.types[self.types[array][1][0]][0] != 23:
                scalar, length = self.types[array][1]
                self.types["vector", scalar] = (23, (scalar, 1))
                self.types[array] = (28, (("vector", scalar), length))

    def run(self, count, buffers, textures, position):
        self.textures = textures
        return super().run(count, buffers, textures, position)

    def _execute(self, op, w, values, memory, pointers, incoming, mask, count):
        run = super()._execute
        place = {61: 2, 62: 0}.get(op)
        if place is not None and isinstance(memory.get(w[place]), Spirv.Shared):  # The one scalar
            pointers["one", w[place]] = (w[place], [np.uint32(0)])
            w = (*w[:place], ("one", w[place]), *w[place + 1:])
        if op == 98:
            x, y = values[w[3]][:2]
            texels = self.textures[values[w[2]][1]].fetch(np.asarray(x).astype(np.int64), np.asarray(y).astype(np.int64))
            values[w[1]] = [texels[..., i] for i in range(4)]
            return None
        if op == 88 and isinstance(values[w[2]], Volume):
            texels = values[w[2]].sample3(*values[w[3]][:3])
            values[w[1]] = [texels[..., i] for i in range(4)]
            return None
        if op == 96 and w[5:] == (0,):  # A gather with the operands "None"
            return run(op, w[:5], values, memory, pointers, incoming, mask, count)
        shared = lambda pointer: pointer in pointers and isinstance(memory.get(pointers[pointer][0]), Spirv.Shared)
        if op == 62 and shared(w[0]):
            return run(op, w, {**values, w[1]: [values[w[1]]]}, memory, pointers, incoming, mask, count)
        targets = run(op, w, values, memory, pointers, incoming, mask, count)
        if op == 61 and shared(w[2]):
            values[w[1]] = values[w[1]][0]
        return targets


def tool(name, *arguments, **options):
    return subprocess.run([os.path.join(TOOLS, name + ".exe"), *arguments], capture_output=True, text=True, **options)


def flatten(source, output):
    """Without functions and loops, which Spirv.py doesn't run"""
    text = tool("spirv-dis", source, check=True).stdout
    text = re.sub(r"(OpLoopMerge \S+ \S+) None", r"\1 Unroll", text)  # The optimizer only unrolls what asks for it
    tool("spirv-as", "--target-env", "vulkan1.0", "--preserve-numeric-ids", "-o", output, input=text, check=True)
    tool("spirv-opt", "-O", "--loop-unroll", "-O", "--loop-unroll", "-O", output, "-o", output, check=True)
    return Shader(output)


def compile_all(shaders, output, names=None, builds=BUILDS):
    """Luma's composites and guides in every build, or only some of them. The first one's by name."""
    files = {file.split("_0x")[0]: file for file in os.listdir(shaders) if file.startswith("DeferredComposite")}
    entries = {"DeferredCompositeRT": (files["DeferredCompositeRT"], "main"), "DeferredComposite": (files["DeferredComposite"], "main"), "Guides": ("Luma_Youngblood_RayReconstruction.hlsl", "guides_cs"),
               "Opaque": ("Luma_Youngblood_RayReconstruction.hlsl", "opaque_cs"), "Blur": ("Luma_Youngblood_RayReconstruction.hlsl", "blur_cs"),
               **{name: ("Luma_Youngblood_SRInputs.hlsl", entry) for name, entry in (("Output", "output_cs"), ("Sanitize", "sanitize_cs"), ("Outlines", "outlines_cs"), ("Scene", "scene_cs"), ("Mask", "mask_cs"))}}
    entries = {name: entry for name, entry in entries.items() if names is None or name in names}
    jobs = {}
    for name, (file, entry) in entries.items():
        shifts = ["-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", str(SAMPLER), "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"] if file.startswith("Luma_") else []
        for i, build in enumerate(builds):
            defines = {"_VULKAN": 1, "_D3D11": 0, "_D3D12": 0, **{f"LUMA_{buffer}_CB_INDEX": f"b{slot}, space7" for buffer, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))}, **build}
            path = os.path.join(output, name + str(i))
            command = [os.path.join(TOOLS, "dxc.exe"), "-T", "cs_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-WX", *shifts, "-I", shaders, "-I", GAME, "-I", CORE]
            command += [argument for key, value in defines.items() for argument in ("-D", f"{key}={value}")] + [os.path.join(shaders, file), "-Fo", path]
            jobs[name, i] = path, subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    broken = []
    for (name, i), (path, job) in jobs.items():
        messages = job.communicate()[0]
        if job.returncode == 0:
            messages = tool("spirv-val", "--target-env", "vulkan1.0", path).stderr
        if job.returncode != 0 or messages:
            broken.append(f"{name} {builds[i]}: {messages[:600]}")
    check(f"{len(jobs)} shaders compile without warnings and are valid", not broken, "\n".join(broken))
    if broken:
        sys.exit(1)
    return {name: Shader(os.path.join(output, name + "0")) for name in entries}


# ---- Inputs ----

random = np.random.default_rng(7)
Y, X = (axis.ravel() for axis in np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), indexing="ij"))
COUNT = len(X)
POSITION = [X.astype(np.uint32), Y.astype(np.uint32), np.uint32(0)]
FOG = np.frombuffer(np.uint32(6).tobytes(), F32)[0]  # Both kinds of scattering
CORNERS = "frustumvectl", "frustumvectr", "frustumvecbl", "frustumvecbr"
VIEW = {"ssdoparms": [1, 0, 2, 4], "nummultisamples": [0, 0, 1, 0], "framenumber": [5, 0, 0, 0], "ssrparms2": [GAME_ON, 50, 5, 94.067], "ssrparms": [1, 0.03, 0, 3], "frustumvectl": [-1.08621, 0.905845, 0.562132, 0],
        "frustumvectr": [0.905572, 1.08693, 0.56119, 0], "resolutionscale": [SCENE, SCENE, 1 / SCENE, 1 / SCENE], "frustumvecbl": [-1.0866, 0.9056, -0.5601, 0], "frustumvecbr": [0.9052, 1.0867, -0.561, 0],
        "ssdoparms2": [0, 0, 0, 0], "lightscatteringres": [160, 90, 4, 0], "fogparms": [0, 0, 0, FOG], "lightscatteringparms": [0, 200, 0, 0], "projectionmatrixz": [0, 0, -1.00002, -0.0600009],
        "globalvieworigin": [0, 0, 0, 0], "znearfar": [0.06, 3000, 0, 1 / 3000], "skylightingparms": [0, 0, 0, 1], "sunlatitude": [0.3, 0, 0, 0], "sunlongitude": [0.2, 0, 0, 0], "sunintensity": [1, 0, 0, 0],
        "decouplesuncolorfromsky": [0, 0, 0, 0], "suncolor": [1, 0.9, 0.7, 0], "forcedaspectscale": [1, 1, 0, 0]}
ROWS = list(VIEW)
INSTANCE = [1 / (SCENE * WIDTH), 1 / (SCENE * HEIGHT), 1 / WIDTH, 1 / HEIGHT]


def noise(*components, height=HEIGHT, width=WIDTH):
    return random.random((height, width, 4)).astype(F32) * np.asarray(components, F32)


def texture(texels):
    return Spirv.Texture(np.repeat(texels[..., None], 4, -1) if texels.ndim == 2 else texels)


def get_device_depth(view_depth):
    return F32(1.00002 - 0.0600009 / view_depth)


def get_forward():
    """The view's direction, at a depth of 1, and as the normals are encoded"""
    corners = np.asarray([VIEW[name][:3] for name in CORNERS])
    forward = np.linalg.lstsq(corners, np.ones(4), rcond=None)[0]
    octahedral = forward / np.abs(forward).sum()
    assert octahedral[2] >= 0 or abs(octahedral[2]) < 1e-3
    return forward, octahedral[:2]


def get_images():
    """By their place in the game's shader"""
    view_depth = 2 + 0.02 * np.arange(WIDTH) + random.random((HEIGHT, WIDTH)) * 0.02
    depth = get_device_depth(view_depth)
    depth[::13, ::5] = 1
    traced = noise(3, 3, 3, 0) ** 3
    compressed = traced / (1 + 5 * (traced @ np.asarray([0.299, 0.587, 0.114, 0], F32)))[..., None]
    compressed[..., 3] = view_depth * 0.01
    volume = lambda height: Volume([noise(1, 1, 1, 1, height=height, width=16) for _ in range(4)])
    half = lambda: texture(noise(1, 1, 1, 1, height=HEIGHT // 2, width=WIDTH // 2))
    unorm = lambda texels: np.round(texels * 255) / F32(255)
    return {1: half(), 2: Spirv.PointSampler(), 3: texture(depth), 4: volume(9), 5: volume(9), 6: volume(16), (1, 1): half(), (1, 2): texture(compressed), (1, 3): texture(unorm(noise(1, 1, 1, 1))),
            (1, 4): texture(noise(2, 2, 0, 0) - F32(1)), (1, 5): texture(unorm(noise(1, 1, 1, 1)[..., 0])), (1, 6): texture(noise(2, 2, 2, 1)), (1, 7): texture(noise(4, 4, 4, 1)), (1, 8): texture(noise(0, 0, 0, 0))}


def pack(changes):
    return b"".join(np.asarray((VIEW | changes)[row], F32).tobytes() for row in ROWS)


def run_composite(shader, images, **changes):
    buffers = {0: pack(changes), (1, 0): np.asarray(INSTANCE, F32).tobytes()}
    written = shader.run(COUNT, buffers, images, POSITION)
    targets = written["image", (1, 7)], written["image", (1, 8)]
    return targets[0][:, :3] if np.array_equal(*targets, equal_nan=True) else np.full((COUNT, 3), np.nan, F32)


def run_pass(shader, *textures):
    """One of the two before the TAA"""
    return shader.run(COUNT, {}, dict(enumerate(textures)), POSITION)["image", UAV]


def check_in_place(output, sanitize, outlines, composite):
    """The two passes that write into the image that they read"""
    scene = (noise(4, 4, 4, 1) - F32(0.5)) * F32(4)
    scene.reshape(-1, 4)[:6, :3] = np.asarray([np.nan, np.inf, -np.inf, 65504, 64512, 0], F32)[:, None]
    copied = run_pass(output, texture(scene))
    sanitized = sanitize.run(COUNT, {}, {UAV: texture(scene)}, POSITION)["image", UAV]
    check("the upscaler's image in its place: as into the game's, finite and not below 0", np.array_equal(sanitized, copied) and np.isfinite(copied).all() and (copied >= 0).all())
    # The game's outlines are half as large as the scene's image
    scene, lines = noise(4, 4, 4, 1), noise(2, 2, 2, 0, height=HEIGHT // 2, width=WIDTH // 2) * (random.random((HEIGHT // 2, WIDTH // 2, 1)) < 0.3)
    pixel, average = [WIDTH, HEIGHT, 1 / WIDTH, 1 / HEIGHT], texture(np.full((2, 2), F32(0.5)))
    for name, manual in (("the game's", 0), ("a manual", 1)):
        exposure = [manual, 0.25, 0, 0]
        ours = outlines.run(COUNT, {CBUFFER: np.asarray(exposure + pixel, F32).tobytes()}, {0: texture(lines), 1: average, UAV: texture(scene)}, POSITION)["image", UAV]
        buffers = {0: np.asarray([1, 1, 1, 1] * 2 + exposure, F32).tobytes(), (1, 0): np.asarray(pixel, F32).tobytes()}
        theirs = composite.run(COUNT, buffers, {(1, 1): average, (1, 2): texture(lines), (1, 3): texture(scene)}, POSITION)["image", (1, 3)]
        drawn = ~np.isnan(theirs[:, 0])  # What isn't written is NaN here
        same = np.array_equal(drawn, ~np.isnan(ours[:, 0])) and 0 < drawn.sum() < COUNT
        check(f"the outlines into the scene's copy, with {name} exposure: as the game adds them", same and get_error(ours[drawn, :3], theirs[drawn, :3]) < 1e-5)


def check_scene(shader):
    """The scene before the depth of field and the upscaler, in place: what isn't written is NaN here"""
    texels = np.full((HEIGHT, WIDTH, 4), F32(0.3))
    good, bad = [[0, 0, 0], [0.5, 2, 300], [64512, 1, 0], [-0.0, 6e-8, 1]], [[-0.1, 0.2, 3], [1, -6e-8, 1], [1, np.nan, 2], [np.inf, 1, -np.inf], [65504, 0, 1]]
    texels.reshape(-1, 4)[:9, :3] = np.asarray(good + bad, F32)
    written = shader.run(COUNT, {}, {UAV: texture(texels)}, POSITION)["image", UAV]
    check("the scene in its place: pixels in the format's range aren't written", np.isnan(written[:4]).all() and np.isnan(written[9:]).all())
    check("the scene in its place: negative and NaN give 0, infinity the largest, alpha 1", np.allclose(written[4:9], [[0, 0.2, 3, 1], [1, 0, 1, 1], [1, 0, 2, 1], [64512, 1, 0, 1], [64512, 0, 1, 1]]))


def check_mask(shader):
    """A negative color in the scene or before its transparents is black to the reactive mask"""
    def run(scene, opaque, exposure=4):
        rows = np.zeros((25, 4), F32)
        rows[[3, 18, 23]] = [1, 1, 1, 1], [WIDTH, HEIGHT, 1 / WIDTH, 1 / HEIGHT], [1, 0, 0.05, 0]  # No threshold and no previous frame: the reactivity itself
        fill = lambda *values: texture(np.broadcast_to(np.asarray(values, F32), (HEIGHT, WIDTH, 4)).copy())
        images = {0: fill(0.5, 0, 0, 0), 2: fill(*scene, 1), 3: fill(*opaque, 1), 4: fill(exposure, 0, 0, 0), 5: fill(0, 0, 0, 0), 6: fill(0, 0, 0, 0), 7: fill(1, 0, 0, 0)}
        written = shader.run(COUNT, {CBUFFER: rows.tobytes()}, images, POSITION)
        return [written["image", UAV + i][:, 0] for i in (0, 1)]

    difference = 8 / 9 - 0.2 / 1.2
    check("the mask: the exposed and tonemapped difference", all(np.allclose(result, difference, atol=1e-5) for result in run([0.05, 2, 0.05], [0.05, 0.05, 0.05])))
    black = [run([-0.24, 0.05, 0.05], [0, 0.05, 0.05]), run([0, 0.05, 0.05], [-0.24, 0.05, 0.05]), run([-0.25] * 3, [-0.01] * 3), run([np.nan, 0, 0], [0, 0, 0])]  # The curve's pole is at -0.25
    check("the mask: a negative color, before the transparents too, isn't something new", not np.any(black), f"up to {np.max(black):.2f}")


def run_guides(shader, images, albedo):
    textures = dict(enumerate((images[3], images[1, 3], images[1, 4], images[1, 5], albedo)))
    written = shader.run(COUNT, {CBUFFER: pack({}) + np.asarray(INSTANCE, F32).tobytes()}, textures, POSITION)
    return [written["image", UAV + i] for i in range(4)]


def get_error(ours, theirs):
    """The largest, of the value or of 1e-3"""
    if not np.isfinite(ours).all() or not np.isfinite(theirs).all():
        return np.inf
    return float((np.abs(ours - theirs) / np.maximum(np.abs(theirs), 1e-3)).max())


def get_texels(image, components=4):
    return image.texels.reshape(COUNT, -1)[:, :components]


# ---- Checks ----

def check_interfaces(ours, game):
    mine, theirs = ours["DeferredCompositeRT"].bindings(), game.bindings()
    kind = lambda value: value[0] if isinstance(value, tuple) else value
    theirs[1, 1] = mine[1, 1]  # Without the sampler that the game has there: Luma reads it with another one
    same = {key: kind(value) for key, value in mine.items()} == {key: kind(value) for key, value in theirs.items()} and all(mine[key] == theirs[key] for key in ((0, 0), (1, 0)))
    check("the traced composite: the game's bindings", same and ours["DeferredCompositeRT"].local_size == game.local_size, "" if same else f"{mine} against {theirs}")
    guides = ours["Guides"].bindings()
    offsets = {ROWS.index(name) * 16 for name in ("ssrparms2", "ssrparms", "frustumvectl", "frustumvectr", "resolutionscale", "frustumvecbl", "frustumvecbr")} | {len(ROWS) * 16}
    buffer = guides.pop((0, CBUFFER))
    check("the guides: their constants are the composite's two buffers, 5 images in, 4 out", set(buffer[1:]) == offsets and set(guides) == {(0, i) for i in range(5)} | {(0, UAV + i) for i in range(4)}, f"offsets {buffer[1:]}")


def check_composite(shader, development, game):
    images = get_images()
    on = {"ssrparms2": [LUMA_ON, 50, 5, 94.067]}
    vanilla = run_composite(game, images)
    error = max(get_error(run_composite(build, images, ssrparms2=[GAME_BLUR, 50, 5, 94.067]), vanilla) for build in (shader, development))
    check("off and with the game's blur, in both builds: the game's composite", error < 2e-3, f"off by {error:.1e}")
    # What the game makes without its filter, and without a TAA to hide the dithers from
    expected = run_composite(game, images, ssrparms2=[GAME_ON, 0, 5, 94.067], nummultisamples=[0, 0, 0, 0])
    result = run_composite(shader, images, **on)
    error, change = get_error(result, expected), get_error(vanilla, expected)
    check("on: the game's without its filter and its two dithers", error < 2e-3 and change > 0.1, f"off by {error:.1e}, off and on differ by {change:.1f}")
    others = [run_composite(shader, images, framenumber=[frame, 0, 0, 0], ssrparms=[1, 0.03, 0, frame], ssrparms2=[LUMA_ON, radius, 5, 94.067]) for frame, radius in ((1, 50), (6, 10))]
    check("on: the same at any frame number and radius", all(np.array_equal(other, result) for other in others))
    # Half floats up to the compression's limit and over it: a weighted sum of 0.2, or 1.754 of blue alone
    gray, blue = (np.resize(np.asarray(values, np.float16), COUNT) for values in ([0.19, 0.1998, 0.19995, 0.2, 0.20007, 0.21], [1.74, 1.752, 1.753, 1.754, 1.755, 1.76]))
    rest = np.full(COUNT, 0.03)
    for name, texels in (("gray", [gray, gray, gray, rest]), ("blue", [rest * 0, rest * 0, blue, rest])):
        result = run_composite(shader, images | {(1, 2): Spirv.Texture(np.stack(texels, -1).reshape(HEIGHT, WIDTH, 4))}, **on)
        check(f"on: nothing negative or over a half float from a compressed {name} at its limit", (result >= 0).all() and (result < NO_HIT).all(), f"up to {result.max():.0f}")
    # At 0 and far below it too, as very bright light gives. In the game its target keeps what is in range: no negative color, and infinity, for which
    # Core's patch of the game's shader writes the largest number, and 0 for NaN. Powers of 2 in green, whose sum isn't rounded.
    green, black = np.resize(np.asarray([0.25, 0.5, 1, 2, 64, 1024], F32), COUNT), texture(np.zeros((HEIGHT, WIDTH), F32))
    bright = images | {(1, 2): Spirv.Texture(np.stack([green * 0, green, green * 0, rest.astype(F32)], -1).reshape(HEIGHT, WIDTH, 4)), (1, 5): texture(np.full((HEIGHT, WIDTH), F32(0.5))), (1, 6): black, (1, 7): black}
    at_limit = next(value for value in np.nextafter(1 / F32(0.587), F32([0, 9])).tolist() + [1 / F32(0.587)] if F32(0.587) * F32(value) == 1)  # Of a green of 1
    changes = {"ssrparms2": [GAME_BLUR, 0, at_limit, 94.067], "ssdoparms": [0, 0, 0, 0], "fogparms": [0, 0, 0, 0]}
    raw = run_composite(game, bright, **changes)
    kinds = {"negative": raw < 0, "infinite": np.isposinf(raw), "NaN": np.isnan(raw)}
    expected = np.where(raw >= 0, np.minimum(raw, F32(65024)), F32(0))
    drawn = [run_composite(build, bright, **changes) for build in (shader, development)]
    check("off, with rays too bright for their compression: the game's color in the range of its format", all(kind.any() for kind in kinds.values()) and all(get_error(ours, expected) < 2e-3 for ours in drawn), ", ".join(f"{kind.any(-1).sum()} pixels {name} in the game" for name, kind in kinds.items()))


def check_filter(shader, development, game):
    """The blur without Ray Reconstruction, by which rays hit"""
    images = get_images()
    names = {"game's": (game, GAME_ON), "Luma's": (development, ALL_PIXELS)}  # Each pixel here is a surface of its own
    run = lambda name, images, **changes: run_composite(names[name][0], images, ssrparms2=[names[name][1], 50, 5, 94.067], **changes)
    stored = images[1, 5].texels[..., 0]
    near = images | {(1, 5): texture(np.minimum(stored, F32(220 / 255)))}  # Under 3/4 of the longest distance
    error = get_error(run("Luma's", near), run("game's", near))
    check("the blur where all rays hit: the game's", error < 2e-3, f"off by {error:.1e}")
    compressed = images[1, 2].texels.copy()
    compressed[..., :3] = 0
    missed = images | {(1, 2): texture(compressed), (1, 5): texture(np.ones_like(stored))}
    error = get_error(run("Luma's", missed), run("game's", missed))
    check("the blur where no ray hits: the image based light", error < 2e-3, f"off by {error:.1e}")

    # A flat white mirror-like surface that faces the camera, half as smooth, without anything but its reflections. Every other ray hits, at random.
    names["Luma's"] = shader, GAME_ON
    _, octahedral = get_forward()
    fill = lambda *values: np.broadcast_to(np.asarray(values, F32), (HEIGHT, WIDTH, 4)).copy()
    view_depth, light = 5, 0.02  # Dark enough that the compression doesn't matter
    hits = np.random.default_rng(1).random((HEIGHT, WIDTH)) < 0.5
    rays = fill(light, light, light, 0) / F32(1 + 5 * light) * hits[..., None]
    rays[..., 3] = view_depth * 0.01
    flat = images | {3: texture(np.full((HEIGHT, WIDTH), get_device_depth(view_depth))), (1, 2): texture(rays), (1, 3): texture(fill(1, 1, 1, (1 + 0.5**0.5) / 2)), (1, 4): texture(fill(*octahedral, 0, 0)),
                     (1, 5): texture(np.where(hits, F32(0.5), F32(1))), (1, 7): texture(fill(0, 0, 0, 0))}
    only = {"ssdoparms": [0, 0, 0, 0], "fogparms": [0, 0, 0, 0]}
    inside = (X > 14) & (X < WIDTH * SCENE - 14) & (Y > 10) & (Y < HEIGHT * SCENE - 10)
    is_hit = hits.ravel()
    both = flat | {(1, 6): texture(fill(light, light, light, 0))}  # The probes have the same light: the hits don't matter
    means = {name: run(name, both, **only)[inside, 0] / light for name in names}
    check("the blur where half the rays hit: the full brightness, 0.76 of it in the game", np.abs(means["Luma's"] - 1).max() < 5e-3 and 0.7 < means["game's"].mean() < 0.82, f"{means["Luma's"].mean():.3f} against {means["game's"].mean():.3f}")
    alone = flat | {(1, 6): texture(fill(0, 0, 0, 0))}  # And without theirs it's the part that hits
    parts = {name: run(name, alone, **only)[:, 0] / light for name in names}
    ours, theirs = (parts[name][inside & ~is_hit] for name in ("Luma's", "game's"))
    check("a pixel whose own ray missed gets its neighbours' light, none in the game", abs(ours.mean() - 0.5) < 0.05 and ours.min() > 0.1 and not theirs.any(), f"{ours.min():.2f} to {ours.max():.2f}")
    difference = abs(parts["Luma's"][inside & is_hit].mean() - ours.mean())
    check("as much as one whose ray hit", difference < 0.08, f"{difference:.3f} apart")
    # The rays stop where the surface is too rough for them
    rough = alone | {(1, 3): texture(fill(1, 1, 1, 0.55))}
    check("no light from the rays on a surface that has none", not run("Luma's", rough, **only)[inside].any())


def check_filter_changes(development, composite):
    """The pixels that the blur leaves out, against the development build's blur without that"""
    images = get_images()
    run = lambda mode, images, **changes: run_composite(development, images, **{"ssrparms2": [mode, 30, 5, 94.067], **changes})
    release = run_composite(composite, images, ssrparms2=[GAME_ON, 30, 5, 94.067])
    check("the development build's blur: the release's", np.array_equal(run(GAME_ON, images), release))  # The rest here checks the development build's
    check("another one with All Pixels", not np.array_equal(run(ALL_PIXELS, images), release))
    fill = lambda *values: np.broadcast_to(np.asarray(values, F32), (HEIGHT, WIDTH, 4)).copy()
    forward, octahedral = get_forward()
    # A pixel as wide as on a real screen, or the blur's own test of the depth rejects every tilted normal's neighbours
    narrow = {name: [*(forward + (np.asarray(VIEW[name][:3]) - forward) * 0.04), 0] for name in CORNERS}
    only = {"ssdoparms": [0, 0, 0, 0], "fogparms": [0, 0, 0, 0], **narrow}
    view_depth, encode = 5, lambda smoothness: (1 + smoothness**0.5) / 2
    device_depth = get_device_depth(view_depth)
    noisy = np.random.default_rng(2)
    rays = np.repeat(noisy.random((HEIGHT, WIDTH, 1)) * 0.1, 4, -1).astype(F32)
    rays[..., 3] = view_depth * 0.01
    hits = np.where(noisy.random((HEIGHT, WIDTH)) < 0.7, F32(0.5), F32(1))
    rays[hits == 1, :3] = 0
    flat = images | {3: texture(np.full((HEIGHT, WIDTH), device_depth)), (1, 2): texture(rays), (1, 3): texture(fill(1, 1, 1, encode(0.5))), (1, 4): texture(fill(*octahedral, 0, 0)), (1, 5): texture(hits),
                     (1, 6): texture(fill(0.02, 0.02, 0.02, 0)), (1, 7): texture(fill(0, 0, 0, 0))}
    size = int(WIDTH * SCENE), int(HEIGHT * SCENE)
    drawn = (X < size[0]) & (Y < size[1])
    inside = (X > 14) & (X < size[0] - 14) & (Y > 10) & (Y < size[1] - 10)
    before = run(ALL_PIXELS, flat, **only)
    errors = [get_error(run(mode, flat, **only)[inside], before[inside]) for mode in (TRACED_PIXELS, GAME_ON)]
    check("the blur of one even surface: the same with both changes", max(errors) < 0.02, f"off by {max(errors):.1e}")

    # The sky: a strip and single pixels, with anything in what the rays never wrote. So has the image next to the scene.
    sky = (X.reshape(HEIGHT, WIDTH) % 23 > 17) | (noisy.random((HEIGHT, WIDTH)) < 0.05)
    outside = ~drawn.reshape(HEIGHT, WIDTH)
    depth = np.where(sky, F32(1), device_depth)

    def with_garbage(garbage, distance):
        dirty = [flat[key].texels.copy() for key in ((1, 2), (1, 4), (1, 3), (1, 5))]
        for texels, value in zip(dirty, (garbage, garbage, 0.9, distance)):
            texels[sky | outside] = value
        return flat | {3: texture(depth)} | dict(zip(((1, 2), (1, 4), (1, 3), (1, 5)), map(texture, dirty)))
    ground = drawn & ~sky.ravel()
    kinds = [(np.nan, np.nan), (np.inf, 0), (1000, 0.3), (0, 1)]
    for mode, name in ((TRACED_PIXELS, "Traced Pixels"), (GAME_ON, "Same Surface")):
        results = [run(mode, with_garbage(*kind), **only)[ground] for kind in kinds]
        check(f"{name}: whatever is in the sky's pixels and next to the scene doesn't change the ground", np.isfinite(results[0]).all() and all(np.array_equal(result, results[0]) for result in results))
        # Beside the sky: a mean, and of the ground's rays alone
        dirty = with_garbage(1000, 0.3)
        with_light = lambda light: dirty | {(1, 2): texture(np.where((sky | outside)[..., None], F32(1000), light)), (1, 5): texture(np.where(sky | outside, F32(0.3), F32(0.5)))}
        lit = fill(0.05, 0.05, 0.05, view_depth * 0.01)
        beside = ground & inside & sum(np.roll(sky, shift, axis) for shift in (-1, 1) for axis in (0, 1)).astype(bool).ravel()
        even, noise_left = run(mode, with_light(lit), **only)[beside, 0], run(mode, with_light(rays), **only)[beside, 0].std()
        noise_before = run(mode, with_light(rays), **{**only, "ssrparms2": [mode, 0, 5, 94.067]})[beside, 0].std()
        expected = run(ALL_PIXELS, flat | {(1, 2): texture(lit), (1, 5): texture(np.full_like(hits, 0.5))}, **only)[beside, 0]
        check(f"{name}: beside the sky the blur has the ground's light, and blurs", get_error(even, expected) < 2e-3 and noise_left < 0.6 * noise_before, f"off by {get_error(even, expected):.1e}, {noise_left / noise_before:.2f} of the noise is left")
    # Sky in every second column, so that each read has some of it: what is left of the read still counts
    striped = X.reshape(HEIGHT, WIDTH) % 2 == 1
    stripes = flat | {3: texture(np.where(striped, F32(1), device_depth)), (1, 2): texture(np.where(striped[..., None], F32(0), rays)), (1, 5): texture(np.where(striped, F32(0.3), F32(0.5)))}
    between = inside & ~striped.ravel()
    for mode, name in ((TRACED_PIXELS, "Traced Pixels"), (GAME_ON, "Same Surface")):
        blurred, alone = (run(mode, stripes, **{**only, "ssrparms2": [mode, radius, 5, 94.067]})[between, 0].std() for radius in (30, 0))
        check(f"{name}: a read that is partly the sky's still blurs", blurred < 0.6 * alone, f"{blurred / alone:.2f} of the noise is left")
    theirs = [run(ALL_PIXELS, with_garbage(*kind), **only)[ground] for kind in kinds[2:]]
    check("without it some of that gets in", not np.array_equal(*theirs), f"{(theirs[0] != theirs[1]).any(-1).mean() * 100:.0f} % of the pixels")

    # Tiles of two smoothnesses, then of two normals 90 degrees apart, each with its own light. Then of normals that differ by less than the lobe's width.
    odd = ((X // 8 + Y // 8) % 2 == 1).reshape(HEIGHT, WIDTH)
    light = np.where(odd[..., None], F32(0.1), F32(0.01)) * F32([1, 1, 1, 0])
    light[..., 3] = view_depth * 0.01
    tiles = flat | {(1, 2): texture(light), (1, 5): texture(np.full((HEIGHT, WIDTH), F32(0.5)))}
    # Turned about the view by the same angle to either side, so that both keep the angle to it
    side = np.cross(forward, [0, 0, 1])
    side /= np.linalg.norm(side)

    def turn(angle):
        normal = forward / np.linalg.norm(forward) * np.cos(angle) + side * np.sin(angle)
        encoded = normal / np.abs(normal).sum()
        return encoded[:2] if encoded[2] >= 0 else (1 - np.abs(encoded[1::-1])) * np.where(encoded[:2] >= 0, 1, -1)

    def with_normals(angle):
        return tiles | {(1, 4): texture(np.where(odd[..., None], fill(*turn(angle), 0, 0), fill(*turn(-angle), 0, 0)))}
    cases = {"smoothness": tiles | {(1, 3): texture(np.where(odd[..., None], fill(1, 1, 1, encode(0.5)), fill(1, 1, 1, encode(0.35))))}, "normals": with_normals(np.pi / 4)}
    for name, case in cases.items():
        alone = [run(GAME_ON, case | {(1, 2): texture(np.where((odd == kind)[..., None], light, light * F32([0, 0, 0, 1])))}, **only)[inside, 0] for kind in (True, False)]
        own = np.where(odd.ravel()[inside], *alone)
        other = np.where(odd.ravel()[inside], *alone[::-1])
        mixed = [run(ALL_PIXELS, case | {(1, 2): texture(np.where((odd == kind)[..., None], light, light * F32([0, 0, 0, 1])))}, **only)[inside, 0] for kind in (True, False)]
        leaked = np.where(odd.ravel()[inside], *mixed[::-1])
        check(f"Same Surface: no light from tiles of other {name}", not other.any() and (own > 0).all() and (leaked > 0).any(), f"without it in {(leaked > 0).mean() * 100:.0f} % of the pixels")
    rough = {(1, 3): texture(fill(1, 1, 1, encode(0.35)))}
    for name, angle, more in (("6 degrees", 0.055, {}), ("15 degrees and it is rougher", 0.13, rough)):
        close = with_normals(angle) | more
        check(f"and all of it where the normals differ by {name}", get_error(*(run(mode, close, **{**only, "ssrparms2": [mode, 15, 5, 94.067]})[inside] for mode in (GAME_ON, ALL_PIXELS))) < 0.02)
    # A step in the depth. A read between both depths that is nearly all of the pixel's own passes, as in the game.
    step = (X >= WIDTH // 4).reshape(HEIGHT, WIDTH)
    split = np.where(step[..., None], F32(0.1), F32(0)) * F32([1, 1, 1, 0])
    split[..., 3] = np.where(step, 0.06, 0.05)
    behind = tiles | {(1, 2): texture(split), 3: texture(np.where(step, get_device_depth(6), device_depth))}
    left = inside & (X < WIDTH // 4 - 1)
    leaks = [run(mode, behind, **only)[left].max() for mode in (TRACED_PIXELS, GAME_ON, ALL_PIXELS)]
    check("no light from another depth, but for 0.1 % of it", max(leaks) < 1e-4, f"{max(leaks[:2]):.1e}, without them {leaks[2]:.1e}")
    # Normal maps
    turned = [turn(angle) for angle in np.linspace(-0.3, 0.3, 601)]
    for degrees in (2, 4, 8):
        steps = np.clip(np.round(noisy.normal(0, np.radians(degrees), (HEIGHT, WIDTH)) * 1000).astype(int) + 300, 0, 600)
        bumpy = flat | {(1, 4): texture(np.concatenate([F32(turned)[steps], np.zeros((HEIGHT, WIDTH, 2), F32)], -1)), (1, 5): texture(np.full((HEIGHT, WIDTH), F32(0.5)))}
        kept = [run(mode, bumpy, **only)[inside, 0].std() for mode in (ALL_PIXELS, GAME_ON)]
        print(f"     normals of {degrees} degrees: {kept[1] / kept[0]:.2f} of the noise with All Pixels")


def check_guides(shader, game):
    images, albedo = get_images(), texture(noise(1, 1, 1, 1))
    diffuse, specular, normals, distances = run_guides(shader, images, albedo)
    sky = get_texels(images[3], 1)[:, 0] >= 1
    signed = get_texels(images[1, 3])[:, 3] * 2 - 1
    smoothness = signed * signed
    distance = get_texels(images[1, 5], 1)[:, 0]
    is_sky = (diffuse[sky, :3] == 0.5).all() and not specular[sky, :3].any() and not normals[sky].any() and (distances[sky, 0] == NO_HIT).all()
    check("the sky: albedo 0.5, no reflectance, normal nor roughness, the farthest hit", is_sky and sky.any(), f"{sky.sum()} pixels")
    squared = get_texels(albedo, 3) ** 2
    squared[squared.max(-1) < 0.5 / 255] = 0
    check("the diffuse albedo is the square of what the patched shaders write, 0 for less than half a step of 8 bits", np.allclose(diffuse[~sky, :3], squared[~sky], rtol=1e-6) and (squared[~sky] == 0).all(-1).any())
    # The octahedral decoding, written again
    xy = get_texels(images[1, 4], 2).astype(np.float64)
    z = 1 - np.abs(xy).sum(-1)
    wrapped = (1 - np.abs(xy[:, ::-1])) * np.where(xy >= 0, 1, -1)
    normal = np.concatenate([np.where(z[:, None] >= 0, xy, wrapped), z[:, None]], -1)
    normal /= np.linalg.norm(normal, axis=-1, keepdims=True)
    right = np.allclose(normals[~sky, :3], normal[~sky], atol=1e-5) and np.allclose(normals[~sky, 3], (1 - smoothness[~sky]) ** 2, atol=1e-6)
    check("the normals in the world, and the linear roughness of emissive surfaces too", right and (signed <= 0)[~sky].any())
    # As the rays store it: sqrt(t / TMax) in 8 bits, 1 without a hit
    longest = np.minimum(300 * (smoothness * 0.9 + 0.1) ** 4, 94.067)
    part = np.where(signed > 0, np.clip((smoothness - VIEW["ssrparms"][1]) / 0.2, 0, 1), 0)  # Of the reflections, the traced one
    none = (part < 0.5) | (distance >= 1)
    hit = ~sky & ~none
    check("the hit distance, the farthest one without a hit or where most of the light is image based", np.allclose(distances[hit, 0], (distance**2 * longest)[hit], rtol=1e-4) and (distances[none, 0] == NO_HIT).all() and (distance >= 1)[~sky].any(), f"up to {distances[hit].max():.1f}")
    # The game's reflectance: what its composite makes of white rays that all hit, on black and without fog
    white = np.ones((HEIGHT, WIDTH, 4), F32)
    white[..., 3] = 0.03
    black = texture(np.zeros((HEIGHT, WIDTH), F32))
    theirs = run_composite(game, images | {(1, 2): texture(white), (1, 5): black, (1, 6): black, (1, 7): black}, ssrparms2=[0, 0, 0, 94.067], fogparms=[0, 0, 0, 0])
    # In the scene's part, and smooth enough for nothing but the rays
    traced = ~sky & (signed > 0) & (smoothness > 0.24) & (X < WIDTH * SCENE) & (Y < HEIGHT * SCENE)
    error = get_error(specular[traced, :3], theirs[traced])
    check("the specular albedo is what the game's composite multiplies the rays by", error < 1e-3 and traced.sum() > 100, f"off by {error:.1e} in {traced.sum()} pixels")
    # The probes' reflectance of a rough surface, written again, and the two in between
    direction = np.asarray(VIEW["frustumvecbl"][:3]) + ((X + 0.5) / WIDTH / SCENE)[:, None] * (np.asarray(VIEW["frustumvecbr"][:3]) - VIEW["frustumvecbl"][:3])
    top = np.asarray(VIEW["frustumvectl"][:3]) + ((X + 0.5) / WIDTH / SCENE)[:, None] * (np.asarray(VIEW["frustumvectr"][:3]) - VIEW["frustumvectl"][:3])
    direction = top + (direction - top) * ((Y + 0.5) / HEIGHT / SCENE)[:, None]
    cosine = np.clip(-(direction / np.linalg.norm(direction, axis=-1, keepdims=True) * normal).sum(-1), 0, 1)
    color = get_texels(images[1, 3], 3).astype(np.float64) ** 2
    dull, shiny = (0.095 + smoothness * (0.6 + 4.19 * smoothness)) * (cosine + 0.025) * 2 ** (1 - 14 * cosine), 0.4 + 0.6 * (1 - 2 ** (-9.5 * smoothness * cosine))
    probes = dull[:, None] * (1 - color) + shiny[:, None] * color
    probes[probes.max(-1) < 0.5 / 255] = 0
    rough = ~sky & (part == 0) & (X < WIDTH * SCENE) & (Y < HEIGHT * SCENE)
    error = get_error(specular[rough, :3], probes[rough])
    check("the specular albedo of a rough surface is what the game multiplies its probes by", error < 1e-3 and rough.sum() > 100, f"off by {error:.1e} in {rough.sum()} pixels")
    every = np.concatenate([diffuse[:, :3], specular[:, :3], normals, distances[:, :1]], -1)
    check("all of them finite, the albedos from 0 to 1", np.isfinite(every).all() and every[:, :6].min() >= 0 and every[:, :6].max() <= 1 + 1e-6)


def check_transparents(opaque, blur):
    images = get_images()
    before, after = noise(9, 9, 9, 1), noise(9, 9, 9, 1)
    sky = get_texels(images[3], 1)[:, 0] >= 1
    result = run_pass(opaque, images[3], texture(before), texture(after))
    expected = np.where(sky[:, None], after.reshape(COUNT, 4), before.reshape(COUNT, 4))
    expected[:, 3] = 1
    check("the color before the transparents: the opaque scene, and the TAA's own in the sky, with an alpha of 1", np.array_equal(result, expected))
    broken = before.copy()
    broken.reshape(-1, 4)[:, :3] = np.resize(np.asarray([[-1, 2, np.nan], [np.inf, -np.inf, 0.5]], F32), (COUNT, 3))
    result = run_pass(opaque, images[3], texture(broken), texture(broken))
    check("the color before the transparents: in the range of the upscaler's", np.array_equal(result, np.resize(np.asarray([[0, 2, 0, 1], [64512, 0, 0.5, 1]], F32), (COUNT, 4))))
    after[::2] = before[::2]
    after[1::4] = before[1::4] * F32(1 + 1 / 1024)  # A half float's rounding
    result = run_pass(blur, texture(after), texture(before))[:, 0].reshape(HEIGHT, WIDTH)
    difference = (after - before)[..., :3] @ np.asarray([0.25, 0.5, 0.25], F32)
    check("the depth of field: what it added, exactly 0 where it did nothing", not result[::2].any() and not result[1::4].any() and np.allclose(result[3::4], np.where(np.abs(difference) > 0.02, difference, result)[3::4], atol=1e-5) and result[3::4].any())


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("spirv")
    parser.add_argument("--shaders", default=GAME)
    arguments = parser.parse_args()
    with tempfile.TemporaryDirectory() as output:
        ours = compile_all(arguments.shaders, output)
        original = os.path.join(arguments.spirv, COMPOSITE + ".cs.spv")
        check_interfaces(ours, Shader(original))
        game = flatten(original, os.path.join(output, COMPOSITE))
        composite = flatten(os.path.join(output, "DeferredCompositeRT0"), os.path.join(output, "ours"))
        development = flatten(os.path.join(output, "DeferredCompositeRT2"), os.path.join(output, "development"))  # The only build with all of RT Filter
        check_composite(composite, development, game)
        check_filter(composite, development, game)
        check_guides(ours["Guides"], game)
        check_transparents(ours["Opaque"], ours["Blur"])
        check_scene(ours["Scene"])
        check_mask(ours["Mask"])
        check_in_place(ours["Output"], ours["Sanitize"], ours["Outlines"], flatten(os.path.join(arguments.spirv, OUTLINES + ".cs.spv"), os.path.join(output, OUTLINES + ".spv")))
        check_filter_changes(development, composite)
    return len(failures)


if __name__ == "__main__":
    sys.exit(main())
