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
COMPOSITE = "926CEA19"
GAME_ON, LUMA_ON, GAME_BLUR = 1, 100, -100  # The first of ssrparms2: the game's, and Main.cpp's with Ray Reconstruction and without RTFilterFix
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
        for pointer, storage in self.variables.values():
            array = self.types[pointer][1][1]
            if storage == 4 and self.types[self.types[array][1][0]][0] != 23:
                scalar, length = self.types[array][1]
                self.types["vector", scalar] = (23, (scalar, 1))
                self.types[array] = (28, (("vector", scalar), length))

    def run(self, count, buffers, textures, position):
        self.textures = textures
        return super().run(count, buffers, textures, position)

    def _execute(self, op, w, values, memory, pointers, incoming, mask, count):
        run = super()._execute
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


def compile_all(shaders, output):
    """Luma's composites and guides in every build. The first one's by name."""
    files = {file.split("_0x")[0]: file for file in os.listdir(shaders) if file.startswith("DeferredComposite")}
    entries = {"DeferredCompositeRT": (files["DeferredCompositeRT"], "main"), "DeferredComposite": (files["DeferredComposite"], "main"), "Guides": ("Luma_Youngblood_RayReconstruction.hlsl", "guides_cs"),
               "Opaque": ("Luma_Youngblood_RayReconstruction.hlsl", "opaque_cs"), "Blur": ("Luma_Youngblood_RayReconstruction.hlsl", "blur_cs")}
    jobs = {}
    for name, (file, entry) in entries.items():
        shifts = ["-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", str(SAMPLER), "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"] if file.startswith("Luma_") else []
        for i, build in enumerate(BUILDS):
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
            broken.append(f"{name} {BUILDS[i]}: {messages[:600]}")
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


def get_images():
    """By their place in the game's shader"""
    view_depth = 2 + 0.02 * np.arange(WIDTH) + random.random((HEIGHT, WIDTH)) * 0.02
    depth = (1.00002 - 0.0600009 / view_depth).astype(F32)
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
    error = get_error(run_composite(development, images, ssrparms2=[GAME_BLUR, 50, 5, 94.067]), vanilla)
    check("off and with the game's blur: the game's composite", error < 2e-3, f"off by {error:.1e}")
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


def check_filter(shader, game):
    """The blur without Ray Reconstruction, by which rays hit"""
    images = get_images()
    names = {"game's": (game, GAME_ON), "Luma's": (shader, GAME_ON)}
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
    corners = np.asarray([VIEW[name][:3] for name in ("frustumvectl", "frustumvectr", "frustumvecbl", "frustumvecbr")])
    forward = np.linalg.lstsq(corners, np.ones(4), rcond=None)[0]
    octahedral = forward / np.abs(forward).sum()
    assert octahedral[2] >= 0 or abs(octahedral[2]) < 1e-3
    fill = lambda *values: np.broadcast_to(np.asarray(values, F32), (HEIGHT, WIDTH, 4)).copy()
    view_depth, light = 5, 0.02  # Dark enough that the compression doesn't matter
    hits = np.random.default_rng(1).random((HEIGHT, WIDTH)) < 0.5
    rays = fill(light, light, light, 0) / F32(1 + 5 * light) * hits[..., None]
    rays[..., 3] = view_depth * 0.01
    flat = images | {3: texture(np.full((HEIGHT, WIDTH), 1.00002 - 0.0600009 / view_depth, F32)), (1, 2): texture(rays), (1, 3): texture(fill(1, 1, 1, (1 + 0.5**0.5) / 2)), (1, 4): texture(fill(*octahedral[:2], 0, 0)),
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
    check("the color before the transparents: the opaque scene, and the TAA's own in the sky", np.array_equal(result, expected))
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
        development = flatten(os.path.join(output, "DeferredCompositeRT2"), os.path.join(output, "development"))  # The only build with the game's blur
        check_composite(composite, development, game)
        check_filter(composite, game)
        check_guides(ours["Guides"], game)
        check_transparents(ours["Opaque"], ours["Blur"])
    return len(failures)


if __name__ == "__main__":
    sys.exit(main())
