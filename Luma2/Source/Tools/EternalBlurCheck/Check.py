"""DOOM Eternal: the blur of the ray traced reflections by roughness, on the GPU. No game.

    python Check.py <folder with the game's SPIR-V with names, <hash>.<stage>.spv> [--quiet] [--mutations] [--time] [--gpu amd] [--shader <folder>]

Compiles Luma_DoomEternal_ReflectionsBlur.hlsl as Core does for Vulkan, with warnings as failures, and runs its passes with ReflectionsBlur.hpp's constants
(ReflectionsBlurCheck.cpp, on vulkan-1.dll with the validation layer) on scenes that are made here. How wide the blur is gets compared with the game's GGX
lobe, integrated over the same scenes. --mutations: faults put into the shader on purpose, each of which has to fail. --time: the GPU's time at 1920x1080 and
3840x2160. --shader: a folder with another version of it, as a running
development build reads the real one. VULKAN_SDK: for dxc, the SPIR-V tools and the layer. Needs Visual Studio. Waits for other GPU tests (GpuLock.py)."""
import argparse
import concurrent.futures
import os
import re
import struct
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.join(HERE, "..")
sys.path.insert(0, os.path.join(TOOLS, "DoomToneCheck"))
import Native  # noqa: E402
import Spirv  # noqa: E402

F16, F32 = np.float16, np.float32
LUMA2 = os.path.abspath(os.path.join(TOOLS, "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "DOOM Eternal", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
FILE = "Luma_DoomEternal_ReflectionsBlur.hlsl"
ENTRIES = {"prepare_cs": ({0, 1, 2, 3, 4}, {0, 1}), "shrink_cs": ({0, 1, 2, 3, 4}, {0, 1, 2}), "blur_cs": ({0, 1, 2, 3, 4}, {0}), "resolve_cs": ({0, 1, 2, 3, 4, 5, 6}, {0, 1}), "resolve_undimmed_cs": ({0, 1, 2, 3, 4, 5, 6, 7, 8}, {0, 1, 2})}  # Registers read and written
SOURCES = {"viewdepthmap": 2, "viewspecularmap": 5, "viewnormalmap": 8, "reflectionsmaskmap": 9, "reflectionscompositemap": 10, "directionalocclusionmap": 6}
VIEW = {"projectionmatrixz": 0, "customviewprojectiondepthrangendc": 192, "customviewprojectiondepthbias": 196, "frustumvectl_x": 200, "frustumvectl_y": 204, "frustumvectl_z": 208,
        "frustumvecdirx_x": 212, "frustumvecdirx_y": 216, "frustumvecdirx_z": 220, "frustumvecdiry_x": 224, "frustumvecdiry_y": 228, "frustumvecdiry_z": 232}  # TracedCompositeView
COMPOSITES = "E0BE29F7.cs", "E222EDBB.cs"
MISS = -65504
M = 0.4  # The limit of the smoothness
FOCAL = 960  # Pixels per radian at the center, of a 1080 high screen with a field of view of 90 degrees
PROJECTION = -1.00001, -0.06
results = []


def check(name, passed, detail=""):
    results.append((bool(passed), name, detail))


def tool(name, *arguments, **options):
    return subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", name + ".exe"), *arguments], capture_output=True, text=True, **options)


def compile_ours(folder, output, developments=(0, 1)):
    """The first one's stay"""
    for development in reversed(developments):
        for entry, (reads, writes) in ENTRIES.items():
            command = ["-T", "cs_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-WX", "-I", folder, "-I", GAME, "-I", CORE]
            command += ["-fvk-b-shift", "48", "0", "-fvk-s-shift", "64", "all", "-fvk-u-shift", "96", "all", "-fspv-use-unknown-image-format"]
            for define in ["_VULKAN=1", "_D3D11=0", "_D3D12=0", f"DEVELOPMENT={development}", "TEST=0"] + [f"LUMA_{name}_CB_INDEX=b{slot}, space7" for name, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]:
                command += ["-D", define]
            path = os.path.join(output, entry + ".spv")
            built = tool("dxc", *command, os.path.join(folder, FILE), "-Fo", path)
            assert built.returncode == 0, (built.stdout + built.stderr)[:1200]
            if len(developments) > 1:
                validation = tool("spirv-val", "--target-env", "vulkan1.0", path)
                bindings = set(Spirv.Shader(path).bindings())
                expected = {(0, i) for i in reads} | {(0, 96 + i) for i in writes} | {(0, 48)} | ({(0, 65)} if entry == "resolve_undimmed_cs" else set())
                check(f"{entry}, DEVELOPMENT {development}: compiles without warnings, valid SPIR-V, the bindings of its passes", validation.returncode == 0 and bindings == expected, f"{validation.stderr[:300]} {sorted(bindings ^ expected)}")


# ---- Scenes ----

def normalize(v):
    return v / np.linalg.norm(v, axis=-1, keepdims=True)


class Scene:
    """The composite's inputs. A camera at the origin, y up, that looks along `forward`; everything else has the game's own encoding."""

    def __init__(self, width=192, height=192, forward=(0, 0, 1), focal=FOCAL, screen_height=1080, repeats=1):
        self.width, self.height, self.screen_height, self.repeats = width, height, screen_height, repeats
        forward = normalize(np.float64(forward))
        right = normalize(np.cross([0, 1, 0] if abs(forward[1]) < 0.999 else [0, 0, 1], forward))
        down = -np.cross(forward, right)
        self.frustum_x, self.frustum_y = right * width / focal, down * height / focal
        self.top_left = forward - (self.frustum_x + self.frustum_y) / 2
        y, x = np.mgrid[:height, :width]
        self.x, self.y = x, y
        self.rays = self.top_left + self.frustum_x * ((x + 0.5) / width)[..., None] + self.frustum_y * ((y + 0.5) / height)[..., None]
        shape = height, width
        self.depth = np.full(shape, 5.0)  # View depth
        self.normal = np.broadcast_to(-forward, (*shape, 3)).copy()
        self.smoothness = np.ones(shape)
        self.type = np.ones(shape, int)
        self.light = np.zeros((*shape, 3))  # Of the hits
        self.coverage = np.ones(shape)
        self.distance = np.full(shape, 5.0)  # Negative without a ray, infinite for a miss
        self.weapon = np.zeros(shape, bool)
        self.undims = False  # The last pass with the occlusion too
        self.occlusion = np.full((*shape, 4), 128, np.uint8)

    def set_plane(self, normal, distance):
        """The surface is the plane with that normal, towards the camera, and distance to it"""
        normal = normalize(np.float64(normal))
        self.depth = -distance / (self.rays @ normal)
        self.normal[:] = normal

    def set_uniform(self, smoothness, distance, light=1.0):
        self.smoothness[:], self.distance[:], self.light[:] = smoothness, distance, light

    def set_deviation(self, pixels):
        """The distances for a blur as wide as that at the middle"""
        alpha = (1 - 0.8 * self.get_smoothness()) ** 4
        reach = pixels * np.linalg.norm(self.frustum_x) / self.width / (1.8 * np.sqrt(alpha**2 - 0.2**8))
        self.distance[:] = reach * self.depth * np.linalg.norm(self.rays, axis=-1) / (1 - reach)

    def get_smoothness(self):
        """What is left of it in 8 bits"""
        return (np.round((np.sqrt(self.smoothness) + 1) / 2 * 255) / 255 * 2 - 1) ** 2

    def get_weight(self):
        return np.clip(1 - (1 - self.get_smoothness()) / (1 - M), 0, 1)

    def encode(self):
        normal = normalize(self.normal)
        normal = normal / np.abs(normal).sum(-1, keepdims=True)
        fold = (1 - np.abs(normal[..., 1::-1])) * np.where(normal[..., :2] >= 0, 1, -1)
        octahedral = np.where(normal[..., 2:] < 0, fold, normal[..., :2]).astype(F16)
        # Near 1 and far 0 of a depth that the weapon has squeezed
        z = PROJECTION[1] / self.depth - PROJECTION[0]
        z = 1 - np.where(self.weapon, z - 0.9, z)
        z = np.where(self.type == 0, 0, z).astype(F32)
        specular = np.full((self.height, self.width, 4), 128, np.uint8)
        specular[..., 3] = np.round((np.sqrt(self.smoothness) + 1) / 2 * 255)
        weight = self.get_weight() * np.where(np.isinf(self.distance), 0, self.coverage)
        mask = np.stack([np.round(weight * 255), self.type], -1).astype(np.uint8)
        reflections = np.zeros((self.height, self.width, 4), F32)
        reflections[..., :3] = self.light * weight[..., None]
        reflections[..., 3] = np.where(np.isinf(self.distance), MISS, np.where(self.distance < 0, 0, -np.minimum(self.distance, 65000)))
        return [z, specular, octahedral, mask, reflections.astype(F16)]

    def write(self, path, images=None):
        self.inputs = images or self.encode()
        view = np.zeros(59, F32)
        view[2:4] = PROJECTION
        view[48:59] = [0.1, 0.9, *self.top_left, *self.frustum_x, *self.frustum_y]
        with open(path, "wb") as file:
            file.write(struct.pack("<5If", self.width, self.height, self.screen_height, self.repeats, self.undims, M) + view.tobytes())
            for image in (*self.inputs, self.occlusion):
                file.write(image.tobytes())

    def read(self, path):
        with open(path + ".out", "rb") as file:
            data = file.read()
        os.remove(path + ".out")
        pixels = self.width * self.height
        self.out = np.frombuffer(data, F16, pixels * 4).reshape(self.height, self.width, 4).astype(np.float64)
        self.out_bits = np.frombuffer(data, np.uint16, pixels * 4).reshape(self.height, self.width, 4)
        self.out_mask = np.frombuffer(data, np.uint8, pixels * 2, pixels * 8).reshape(self.height, self.width, 2)
        if self.undims:
            self.out_occlusion = np.frombuffer(data, np.uint16, pixels * 4, pixels * 10).reshape(self.height, self.width, 4)
        self.lit = self.out[..., :3] / np.maximum(self.get_weight(), 1e-9)[..., None]  # Without the surface's own weight
        self.covered = self.out_mask[..., 0] / 255 / np.maximum(self.get_weight(), 1e-9)


def gather(scene, positions):
    """The game's GGX lobe around the pixel's mirror ray: ((x, y), ...) -> what `scene.look(origins, directions)` says of it, weighted"""
    side = 200
    u, v = (np.mgrid[:side, :side] + 0.5) / side
    u, v = u.ravel(), v.ravel()
    found = []
    for x, y in positions:
        ray = scene.top_left + scene.frustum_x * (x + 0.5) / scene.width + scene.frustum_y * (y + 0.5) / scene.height
        origin, view, normal = ray * scene.depth[int(y), int(x)], -normalize(ray), scene.normal[int(y), int(x)]
        alpha = (1 - 0.8 * scene.get_smoothness()[int(y), int(x)]) ** 4
        alpha = np.sqrt(alpha**2 - 0.2**8)  # The blur takes the smoothest surface for a mirror
        cosine = np.sqrt((1 - u) / (1 + (alpha**2 - 1) * u))
        sine = np.sqrt(1 - cosine**2)
        tangent = normalize(np.cross(normal, [0.3, 0.5, 0.8]))
        half = (sine * np.cos(2 * np.pi * v))[:, None] * tangent + (sine * np.sin(2 * np.pi * v))[:, None] * np.cross(normal, tangent) + cosine[:, None] * normal
        v_h, n_v = half @ view, normal @ view
        light = 2 * v_h[:, None] * half - view
        n_l = light @ normal
        # The samples have the density D * n_h / (4 * v_h), the game's visibility is 1 / (4 * (n_l * (1 - alpha) + alpha) * (n_v * (1 - alpha) + alpha))
        weight = np.where((n_l > 0) & (v_h > 0), n_l * v_h / cosine / ((n_l * (1 - alpha) + alpha) * (n_v * (1 - alpha) + alpha)), 0)
        found.append((weight * scene.look(origin, light)).sum() / weight.sum())
    return np.array(found)


def make_edge(smoothness, angle, distance, axis, screen_height=1080, side=224, depth=4.0):
    """A floor `depth` away that the center sees at `angle` from its normal. It mirrors a wall `distance` away, across the center's mirror ray, that is
    white on one side of the center and black on the other. axis: 0 along the screen's x, 1 along its y, the plane of view and normal."""
    angle = np.radians(angle)
    scene = Scene(side, side, forward=(0, -np.cos(angle), np.sin(angle)), focal=screen_height * 8 / 9, screen_height=screen_height)
    scene.set_plane((0, 1, 0), depth * np.cos(angle))
    scene.type[(scene.depth < 0) | (scene.depth > 1000)] = 0  # Over the horizon
    scene.depth[scene.type == 0] = 1000
    center = np.array([0, -np.cos(angle), np.sin(angle)]) * depth
    mirrored = np.array([0, np.cos(angle), np.sin(angle)])
    wall = center + mirrored * distance
    across = np.array([1.0, 0, 0]) if axis == 0 else np.cross([1.0, 0, 0], mirrored)

    def hit(origin, direction):
        t = ((wall - origin) @ mirrored) / np.maximum(direction @ mirrored, 1e-6)
        return t, ((origin + direction * t[..., None] - wall) @ across) > 0

    points = scene.rays * scene.depth[..., None]
    directions = normalize(scene.rays) * [1, -1, 1]
    scene.distance, white = hit(points, directions)
    scene.smoothness[:] = smoothness
    scene.light[:] = np.where(white, 4.0, 0.0)[..., None]
    scene.look = lambda origin, light: hit(origin, light)[1] * (light @ mirrored > 0)
    return scene


def get_width(places, values):
    """Between a quarter and three quarters of the way"""
    values = values if values[-1] > values[0] else values[::-1]
    values = np.maximum.accumulate(values)
    return np.interp(0.75, values, places) - np.interp(0.25, values, places)


# ---- What is checked: each makes scenes, and gets them back drawn ----

CHECKS = []


def drawn(function):
    CHECKS.append(function)
    return function


def get_noise(seed, *shape):
    return np.random.default_rng(seed).random(shape)


@drawn
def check_mirrors():
    mirror = Scene()
    mirror.set_uniform(1, 5, 0)
    mirror.light = get_noise(1, 192, 192, 3) ** 8 * 500
    mirror.coverage = np.round(get_noise(2, 192, 192) * 255) / 255
    mirror.distance = 10 ** (get_noise(3, 192, 192) * 4 - 1)
    mirror.distance[::7] = np.inf
    others = Scene()
    others.set_uniform(0.6, 5)
    others.light = mirror.light
    others.type = np.random.default_rng(4).choice([0, 2, 3], (192, 192))
    unweighted = Scene()
    unweighted.set_uniform(0.3, 5)
    unweighted.type[:, 96:] = 0
    contact = Scene()
    contact.set_uniform(0.6, 1e-4)
    contact.light = mirror.light
    nowhere = Scene()
    nowhere.set_uniform(0.6, -1)
    nowhere.light = mirror.light
    yield mirror, others, unweighted, contact, nowhere
    for scene, name in ((mirror, "a mirror"), (others, "the sky, glass and water"), (unweighted, "a surface below the limit"), (contact, "a rough surface at a contact"), (nowhere, "a rough surface without any distance around")):
        check(f"{name} stays the same to the last bit, light, distance and mask", np.array_equal(scene.out_bits, scene.inputs[4].view(np.uint16)) and np.array_equal(scene.out_mask, scene.inputs[3]))


@drawn
def check_even_light():
    """Of steps, walls and surfaces of any smoothness"""
    scene = Scene(256, 256, forward=(0, -0.5, 1))
    scene.set_plane((0, 1, 0), 2)
    scene.smoothness = 0.45 + 0.5 * np.kron(get_noise(5, 32, 32), np.ones((8, 8))) + 0.05 * get_noise(6, 256, 256)
    scene.light[:] = [3, 0.5, 40]
    scene.distance = 0.05 * 1.03 ** scene.x
    scene.depth[64:100, 40:90] *= 0.8
    scene.normal[64:100, 40:90] = [0, 0, -1]
    scene.type[150:170] = 2
    scene.normal += (get_noise(7, 256, 256, 3) - 0.5) * 0.05
    yield scene,
    ground = scene.type == 1
    before = scene.inputs[4].astype(np.float64)[..., :3]
    weight = scene.get_weight()[..., None]
    error = np.abs(scene.out[..., :3] - weight * scene.light)[ground] / (weight * scene.light)[ground]
    check("even light stays even at edges, steps and the screen's border, with the pixel's own weight", error.max() < 0.004, f"off by {error.max():.1e}")
    difference = np.abs(scene.out_mask[..., 0].astype(int) - scene.inputs[3][..., 0])[ground].max()
    check("so does its weight", difference <= 1 and before.any(), f"off by {difference} of 255")
    check("the type and the distance are the game's", np.array_equal(scene.out_mask[..., 1], scene.inputs[3][..., 1]) and np.array_equal(scene.out_bits[..., 3], scene.inputs[4].view(np.uint16)[..., 3]))


def get_covariance(scene):
    """That the blur should have, for a surface that faces the view: xx, yy, xy in pixels squared"""
    alpha = (1 - 0.8 * scene.get_smoothness()) ** 4
    reach = scene.distance / (scene.distance + np.linalg.norm(scene.rays, axis=-1) * scene.depth)
    deviation = 1.8 * np.sqrt(alpha**2 - 0.2**8) * reach * FOCAL
    x, y = scene.x + 0.5 - scene.width / 2, scene.y + 0.5 - scene.height / 2
    square = (x * x + y * y) / FOCAL**2
    radius = np.maximum(np.hypot(x, y), 1e-9)
    along, across = (deviation * (1 + square)) ** 2, deviation**2  # An angle outwards, and one around the center, which the slanted surface narrows by its cosine
    x, y = x / radius, y / radius
    return along * x * x + across * y * y, along * y * y + across * x * x, (along - across) * x * y


@drawn
def check_energy():
    """A lamp's light on the whole screen. It isn't exactly the one that came in: farther from the middle an angle is more pixels, for the lobe too."""
    scenes = []
    for smoothness in (0.55, 0.65, 0.7, 0.85):
        scene = Scene(640, 640)
        scene.set_uniform(smoothness, 4 if smoothness < 0.6 else 8, 0.0)
        scene.light[310:330, 310:330] = [9, 3, 1]
        scenes.append(scene)
    yield scenes
    for scene in scenes:
        xx, yy, xy = get_covariance(scene)
        x, y, area = scene.x - 319.5, scene.y - 319.5, xx * yy - xy * xy
        wanted = (np.exp(-(yy * x * x + xx * y * y - 2 * xy * x * y) / (2 * area)) / (2 * np.pi * np.sqrt(area))).sum()
        ratio = scene.lit.sum((0, 1)) / scene.light.sum((0, 1))
        check(f"no light is lost or made, smoothness {scene.smoothness[0, 0]}", np.abs(ratio / wanted - 1).max() < 0.01, f"{ratio.round(4)}, the lobe {wanted:.4f}")
        check("and it is spread", scene.lit.max() < 6 and (scene.lit[..., 0] > 0.01).sum() > 1000, f"{scene.lit.max():.2f}")


WIDTHS = [(0.6, 0, 1, 0), (0.7, 0, 4, 0), (0.7, 0, 4, 1), (0.7, 45, 4, 0), (0.7, 45, 4, 1), (0.7, 70, 4, 0), (0.7, 70, 2, 1), (0.8, 0, 12, 0), (0.8, 60, 12, 0), (0.8, 60, 4, 1), (0.9, 0, 30, 0), (0.9, 45, 30, 1), (0.5, 0, 0.5, 0), (0.5, 60, 0.5, 0), (0.6, 60, 1, 0),
          (0.6, 0, 200, 0, 1080, 1024), (0.65, 30, 200, 1, 1080, 1024), (0.9, 0, 30, 0, 2160), (0.8, 45, 4, 1, 2160), (0.7, 0, 2, 0, 1440)]
WIDTHS += [(0.5, 70, 4, 0, 1080, 512), (0.5, 78, 4, 0, 1080, 512), (0.5, 82, 4, 0, 1080, 512)]  # Flat angles
WIDTHS += [(0.65, angle, 4, 0, 1080, 384) for angle in (75, 80, 84, 86)] + [(0.8, angle, 30, 0, 2160, 640) for angle in (75, 80, 84, 86)]
WIDTHS += [(0.65, 78, 1, 1), (0.65, 80, 1, 1), (0.8, 80, 4, 1), (0.8, 84, 4, 1), (0.8, 86, 4, 1)]

LOBES = {}  # Their widths, which take a while


@drawn
def check_widths():
    scenes = [make_edge(*width) for width in WIDTHS]
    yield scenes
    for (smoothness, angle, distance, axis, *rest), scene in zip(WIDTHS, scenes):
        middle = scene.width // 2
        beside = np.array([1, 2, 3, 5, 7, 9, 12, 16, 22, 30, 42, 60, 85, 109, 160, 230, 320, 420])
        beside = beside[beside < middle]
        line = np.concatenate([middle - beside[::-1], [middle], middle + beside])
        positions = [(x, middle) for x in line] if axis == 0 else [(middle, y) for y in line]
        case = smoothness, angle, distance, axis, *rest
        if case not in LOBES:
            LOBES[case] = get_width(line, gather(scene, positions))
        wanted = LOBES[case]
        values = scene.lit[middle, :, 0] if axis == 0 else scene.lit[:, middle, 0]
        got = get_width(np.arange(scene.width), values / 4)
        check(f"as wide as the game's lobe: smoothness {smoothness}, {angle} degrees, a hit at {distance} m, along {'xy'[axis]}, {scene.screen_height} lines", 0.88 < got / wanted < 1.12, f"{got:.1f} pixels, the lobe {wanted:.1f}: {got / wanted:.2f}")


def get_moments(scene):
    light = scene.lit[..., 0] / scene.lit[..., 0].sum()
    x, y = scene.x - (light * scene.x).sum(), scene.y - (light * scene.y).sum()
    return ((light * moment).sum() for moment in (x * x, y * y, x * y))


@drawn
def check_slant():
    """A surface that leans to the upper right by 60 degrees: a lamp gets an ellipse, twice as long as wide. The same one where it should be larger than the blur can be."""
    def make(smoothness, distance, screen_height, side):
        scene = Scene(side, side, screen_height=screen_height)
        scene.set_plane((np.sin(np.pi / 3) * np.sqrt(0.5), np.sin(np.pi / 3) * np.sqrt(0.5), -0.5), 2)
        scene.set_uniform(smoothness, distance, 0.0)
        scene.light[side // 2 - 3:side // 2 + 3, side // 2 - 3:side // 2 + 3] = 900
        return scene
    scenes = make(0.75, 4, 1080, 224), make(0.6, 1000, 360, 640), make(0.45, 1000, 300, 640)
    yield scenes
    for scene, limit, wanted in zip(scenes, (None, 360, 300), (-0.6, -0.59, -0.53)):  # The roughest one's lobe is rounder
        xx, yy, xy = get_moments(scene)
        name = "as wide as the blur can be" if limit else "a lamp in a surface that leans to a side is an ellipse on that slant"
        passed = abs(xy / np.sqrt(xx * yy) - wanted) < 0.05 and 0.9 < xx / yy < 1.11
        if limit:
            passed &= 0.95 < np.sqrt(max(xx, yy)) / (0.19 * limit) < 1.05
        check(f"{name}, the lobe's shape", passed, f"correlation {xy / np.sqrt(xx * yy):.2f}, the lobe's {wanted}; deviations {np.sqrt(xx):.1f} {np.sqrt(yy):.1f}" + (f", at most {0.19 * limit:.1f}" if limit else ""))


HEIGHTS = {1080: 2, 1440: 3, 2160: 4}  # And the side of a block


@drawn
def check_crossing():
    """From a mirror to a blur of 10 pixels: a picture's edge gets wider all the way, also where the small images take over"""
    scenes = []
    for height in HEIGHTS:
        scene = Scene(192, 512, focal=height * 8 / 9, screen_height=height)
        scene.set_uniform(0.7, 1, 0.0)
        scene.light[:, 97:] = 1
        variance = (0.2 * 50 ** (scene.y / 512)) ** 2
        scene.set_deviation(np.sqrt(variance))
        scene.wanted = np.sqrt(variance[:, 0])
        scenes.append(scene)
    yield scenes
    for scene in scenes:
        rise = np.diff(scene.lit[:, :97, 0], axis=1)  # The dark half, which isn't rounded much
        got = np.sqrt(2 * (rise * (np.arange(96) - 96) ** 2).sum(1))
        far = (scene.wanted > 0.6) & (scene.wanted < 9)
        ratio, change = (got / scene.wanted)[far], np.diff(np.log(np.maximum(got, 1e-3)))[far[1:]]
        check(f"a blur that grows has no jump where the small images take over, {scene.screen_height} lines", 0.85 < ratio.min() and ratio.max() < 1.15 and np.abs(change).max() < 0.05, f"width {ratio.min():.2f} to {ratio.max():.2f} of the wanted one, by row at most {np.abs(change).max():.3f}")


@drawn
def check_blocks():
    """The same picture at all places in a block of the small images"""
    cases = []
    for height, side in HEIGHTS.items():
        for pixels in (side, 2 * side, 6 * side):  # The deviation. The first is the least that the small images have alone.
            for x, y in [(0, 0), (1, 0), (0, 1), (side - 1, side - 1)]:
                scene = Scene(24 * side + 96, 24 * side + 96, focal=height * 8 / 9, screen_height=height)
                scene.set_uniform(0.7, 1, 0.0)
                scene.set_deviation(pixels)
                middle = 12 * side + 48
                scene.light[middle + y:middle + y + 2, middle + x:middle + x + 2] = 1000
                cases.append((scene, height, side, pixels, x, y))
    yield [case[0] for case in cases]
    for i in range(0, len(cases), 4):
        images = [scene.lit[8 + y:-16 + y or None, 8 + x:-16 + x or None, 0] for scene, *_, x, y in cases[i:i + 4]]
        _, height, side, pixels = cases[i][:4]
        error = max(np.abs(image - images[0]).max() for image in images[1:]) / images[0].max()
        check(f"a lamp that moves by a pixel looks the same, {height} lines, a blur of {pixels:.1f} pixels", error < 0.13, f"off by {error:.3f} of its light")


@drawn
def check_crawl():
    """A detailed floor that slides by thirds of a pixel, with the detail that the rays see at each pixel's place. Its bumps are as large on the screen at both heights."""
    def noise(x, y, seed):  # Of waves of 3 pixels and more
        random = np.random.default_rng(seed)
        value = 0
        for _ in range(40):
            frequency, angle, phase = random.uniform(0.02, 0.33), *random.uniform(0, 2 * np.pi, 2)
            value = value + np.sin(2 * np.pi * frequency * (x * np.cos(angle) + y * np.sin(angle)) + phase)
        return value / np.sqrt(20)
    cases = []
    for height in (1080, 2160):
        for shift in range(7):
            scene = Scene(256, 256, focal=height * 8 / 9, screen_height=height)
            x, y = scene.x + shift / 3, scene.y + shift / 7
            u, v = x * 1080 / height, y * 1080 / height
            scene.set_uniform(0.7, 0.5)
            scene.light[:] = np.maximum(1 + noise(x, y, 1), 0)[..., None] ** 2
            scene.distance *= 1 + 0.3 * np.tanh(noise(u / 4, v / 4, 2))
            scene.smoothness += 0.03 * np.tanh(noise(u / 2, v / 2, 3))
            tilt = 0.02 * noise(u / 3, v / 3, 4), 0.02 * noise(u / 3, v / 3, 5)
            scene.normal = np.stack([*tilt, -np.ones((256, 256))], -1)
            scene.shift = shift / 3, shift / 7
            cases.append(scene)
    yield cases
    for i, (height, limit) in enumerate(((1080, 0.05), (2160, 0.02))):
        moved = []
        for scene in cases[7 * i:7 * i + 7]:  # Back by the shift
            frequency_x, frequency_y = np.fft.fftfreq(160), np.fft.fftfreq(160)
            taper = np.outer(np.hanning(160), np.hanning(160))
            spectrum = np.fft.fft2((scene.lit[48:208, 48:208, 0] - 2) * taper)
            moved.append((np.fft.ifft2(spectrum * np.exp(-2j * np.pi * (frequency_x * scene.shift[0] + frequency_y[:, None] * scene.shift[1]))).real)[40:120, 40:120])
        crawl = np.std(moved, axis=0).max() / 2
        check(f"a floor that slides doesn't crawl, {height} lines", crawl < limit, f"at most {crawl:.4f} of its light")


@drawn
def check_contact():
    """A striped wall that stands on the floor"""
    scene = Scene(256, 256, forward=(0, -0.6, 1))
    scene.set_plane((0, 1, 0), 2)
    points, directions = scene.rays * scene.depth[..., None], normalize(scene.rays) * [1, -1, 1]
    foot = points[90, 128, 2]
    scene.distance = (foot - points[..., 2]) / directions[..., 2]
    scene.distance[:90] = -1
    scene.type[:90] = 0
    stripes = np.floor((points[..., 0] + directions[..., 0] * scene.distance) * 25) % 2
    scene.light = np.where(stripes, 4.0, 0.0)[..., None] * np.ones(3)
    scene.smoothness[:] = 0.6
    yield scene,
    contrast = scene.lit[90:, 64:192, 0].std(1) / scene.light[90:, 64:192, 0].std(1)
    check("sharp at the contact, softer with the distance", contrast[0] > 0.97 and contrast[1] > 0.9 and contrast[60] < 0.35 and (np.diff(contrast[:60]) < 0.03).all(), f"contrast {contrast[[0, 1, 5, 10, 20, 60]].round(3)}")


@drawn
def check_leaks():
    def halves(change):
        scene = Scene()
        scene.set_uniform(0.65, 20, 0.0)
        scene.light[:, :96] = 100
        change(scene, np.s_[:, 96:])
        return scene

    def step(scene, half): scene.depth[half] *= 1.06
    def corner(scene, half): scene.normal[half] = [1, 0, -0.2]
    def weapon(scene, half): scene.weapon[half] = True
    def smoother(scene, half): scene.smoothness[half] = 0.97
    def of_type(kind):
        def change(scene, half): scene.type[half] = kind
        return change
    def far_right(scene, half): scene.light[:, :96], scene.light[half] = 0, 100
    names = {"a step in depth": step, "a corner": corner, "the weapon": weapon, "a much smoother surface": smoother, "the sky": of_type(0), "a blended surface": of_type(2)}
    scenes = {name: halves(change) for name, change in names.items()}
    open_ = halves(lambda scene, half: None)
    near = halves(lambda scene, half: scene.distance.__setitem__(half, 0.02))
    beside = halves(lambda scene, half: (far_right(scene, half), scene.distance.__setitem__(half, 0.02)))
    def beside_near(scene, half): scene.distance[:, :96] = 1
    line = halves(beside_near)
    curved = halves(lambda scene, half: None)
    slant = np.radians((curved.x - 96) * 0.3)
    curved.normal = np.stack([np.sin(slant), 0 * slant, -np.cos(slant)], -1)
    yield *scenes.values(), open_, near, beside, curved, line
    for name, scene in scenes.items():
        check(f"nothing goes over {name}", not scene.out[:, 96:, :3].any() and np.abs(scene.lit[:, :96] / 100 - 1).max() < 0.01, f"{scene.out[:, 96:, :3].max():.1e}")
    check("where there's no edge it does", open_.lit[96, 100, 0] > 20, f"{open_.lit[96, 100, 0]:.1f}")
    check("a near hit doesn't get the light of far ones beside it, and stays off them", near.lit[:, 98:].max() < 0.5 and beside.lit[:, :94].max() < 1, f"{near.lit[:, 98:].max():.2f} {beside.lit[:, :94].max():.2f}")
    row = line.lit[96, :, 0]
    check("between hits at 1 and 20 m the light fades to both sides, without a line", np.abs(np.diff(row)).max() < 4.5 and row[90] < 80 and row[101] > 20, f"{row[[70, 90, 95, 96, 101, 120]].round(1)}")
    flat, bent = (scene.lit[96, 104:, 0].sum() for scene in (open_, curved))
    check("a curved surface, whose rays fan out, is blurred less", bent < flat * 0.6 and bent > 0, f"{bent:.0f} of {flat:.0f}")


@drawn
def check_misses():
    scene = Scene()
    scene.set_uniform(0.75, 20, 5.0)
    scene.distance[:, 96:] = np.inf
    dark = Scene()
    dark.set_uniform(0.75, 20, 5.0)
    dark.coverage[:, 96:] = 0.25
    yield scene, dark
    for case, name, end in ((scene, "misses", 0), (dark, "hits behind smoke", 0.25)):
        kept = case.covered > 0.1
        ratio = case.lit[..., 0][kept] / case.covered[kept]
        check(f"between hits and {name}, light and coverage fade together", np.abs(ratio / 5 - 1).max() < 0.06, f"light by coverage from {ratio.min():.2f} to {ratio.max():.2f}")
        row = case.covered[96]
        check("without a step", (np.diff(row) < 0.006).all() and np.diff(row).min() > -0.06 and abs(row[95:97].mean() - (1 + end) / 2) < 0.04 and row[0] > 0.97 and abs(row[-1] - end) < 0.02, f"{row[[0, 80, 95, 96, 112, 191]].round(2)}")


@drawn
def check_broken():
    def make(value):
        scene = Scene()
        scene.set_uniform(0.7, 6, 1.0)
        images = scene.encode()
        places = get_noise(8, 192, 192) < 0.02
        images[4][places, :3] = value
        return scene, images
    zeros, broken = make(0), [make(value) for value in (np.nan, -np.inf, -5)]
    every = Scene()
    images = every.encode()
    bad = [np.nan, np.inf, -np.inf, 65504, -65504, 0, -1, 1]
    random = np.random.default_rng(9)
    for i in (0, 2, 4):
        image = images[i] = images[i].copy()
        places = random.random(image.shape) < 0.3
        image[places] = random.choice(bad, places.sum()).astype(image.dtype)
    images[1][..., 3] = random.integers(100, 256, (192, 192))
    yield (*zeros,), *broken, (every, images)
    for scene, _ in broken:
        check("NaN, an infinity or a negative light is black, and its neighbours don't notice", np.array_equal(scene.out_bits, zeros[0].out_bits) and zeros[0].out[..., :3].any())
    check("from any broken input: finite light that isn't negative, and a weight", np.isfinite(every.out[..., :3]).all() and every.out[..., :3].min() >= 0)


@drawn
def check_shift():
    def make(x, y):
        scene = Scene(256, 256, focal=60000)  # So narrow a view that all pixels see alike
        scene.set_uniform(0.7, 0.012)
        noise = get_noise(10, 400, 400) ** 6 * 20
        scene.light[:] = noise[y:y + 256, x:x + 256, None]
        scene.distance *= 1 + get_noise(11, 400, 400)[y:y + 256, x:x + 256]
        scene.smoothness -= 0.1 * get_noise(12, 400, 400)[y:y + 256, x:x + 256]
        return scene
    scenes = make(0, 0), make(37, 21), make(0, 0)
    yield scenes
    first, second, again = scenes
    here, there = first.out[21 + 80:21 + 176, 37 + 80:37 + 176, :3], second.out[80:176, 80:176, :3]
    error = np.abs(here - there).max() / here.mean()
    check("a picture that moves by whole pixels gives the same one there", error < 0.02 and np.abs(first.out - first.inputs[4]).max() > 1, f"off by {error:.1e}")
    check("the same input gives the same output, to the last bit", np.array_equal(first.out_bits, again.out_bits))


@drawn
def check_details():
    """Tiles of a normal map, each of which mirrors something else"""
    scene, flat, gloss = Scene(), Scene(), Scene()
    odd = (scene.x // 6 + scene.y // 6) % 2 == 1
    for case in (scene, flat, gloss):
        case.set_uniform(0.8, 20)
        case.light[:] = np.where(odd, 4.0, 0.5)[..., None]
    scene.normal = np.where(odd[..., None], [np.sin(0.1), 0, -np.cos(0.1)], [-np.sin(0.1), 0, -np.cos(0.1)])
    gloss.light[:] = 2
    gloss.smoothness = np.where(odd, 0.8, 0.7)
    yield scene, flat, gloss
    kept, lost = (case.lit[40:150, 40:150, 0].std() / case.light[40:150, 40:150, 0].std() for case in (scene, flat))
    check("the detail of a normal map stays", kept > 0.95 and lost < 0.4, f"contrast {kept:.2f}, on a flat surface {lost:.2f}")
    ratio = np.ptp(gloss.out[..., 0] / gloss.get_weight()) / 2
    check("and that of the smoothness", ratio < 0.01, f"{ratio:.1e}")


@drawn
def check_untraced():
    """Pixels without a ray: SSR's, with light and a weight, and those that nothing was traced for, with neither"""
    def make(kind):
        scene = Scene()
        scene.set_uniform(0.7, 6, 3.0)
        places = get_noise(13, 192, 192) < 0.3
        places[80:110, 60:120] = True
        if kind:
            scene.distance[places] = -1
            scene.coverage[places] = kind == "SSR"
            scene.light[places] = 50
        return scene, places
    (full, _), (none, places), (ssr, _) = make(None), make("none"), make("SSR")
    yield full, none, ssr
    for scene, name in ((none, "that nothing was traced for"), (ssr, "of SSR")):
        error = np.abs(scene.lit[~places] / 3 - 1).max(), np.abs(scene.covered[~places] - 1).max()
        check(f"pixels {name} don't change their neighbours", max(error) < 0.01, f"off by {error[0]:.1e} {error[1]:.1e}")
        check("and stay as they are", np.array_equal(scene.out_bits[places], scene.inputs[4].view(np.uint16)[places]) and np.array_equal(scene.out_mask[places], scene.inputs[3][places]))


@drawn
def check_lamps():
    """Of 1.5 to 4.5 pixels, at 8 places within a pixel. How many rays hit one changes, but the blur must not make more of that."""
    cases = []
    places = np.random.default_rng(3).random((8, 2)) - 0.5
    for height, smoothness in ((1080, 0.85), (1080, 0.7), (2160, 0.9)):
        for size in (1.5, 2.5, 3.5, 4.5):
            for x, y in places:
                scene = Scene(160, 160, focal=height * 8 / 9, screen_height=height)
                scene.set_uniform(smoothness, 5, 0.0)
                scene.light[(np.abs(scene.x - 80 - x) < size / 2) & (np.abs(scene.y - 80 - y) < size / 2)] = 1000
                cases.append((height, smoothness, size, scene))
    yield [case[-1] for case in cases]
    for i in range(0, len(cases), 8):
        height, smoothness, size, _ = cases[i]
        given, got = (np.array([getattr(case[-1], name)[..., 0].sum() for case in cases[i:i + 8]]) for name in ("light", "lit"))
        kept = got / given
        check(f"a lamp of {size} pixels keeps its light wherever it is, smoothness {smoothness}, {height} lines", 0.97 < kept.min() and kept.max() < 1.02 and np.ptp(kept) < 0.02, f"{kept.min():.3f} to {kept.max():.3f} of it; most by least {given.max() / given.min():.2f} before, {got.max() / got.min():.2f} after")


@drawn
def check_thin():
    """Poles before a wall, and gaps between boards, with stripes in both reflections: as blurred wherever they are in a block"""
    cases = []
    for height, side in HEIGHTS.items():
        for kind in ("pole", "gap"):
            for width in (2, 3, 4):
                for start in range(side):
                    scene = Scene(192, 192, focal=height * 8 / 9, screen_height=height)
                    scene.set_uniform(0.65, 20)
                    thin = (scene.x - start) % 24 < width
                    scene.depth[thin if kind == "pole" else ~thin] = 3
                    scene.light[:] = np.where(scene.y % 16 < 8, 4.0, 0.0)[..., None]
                    cases.append((height, kind, width, thin, scene))
    yield [case[-1] for case in cases]
    for key in dict.fromkeys(case[:3] for case in cases):
        left = [scene.lit[48:144, 48:144, 0].std(0)[part[0, 48:144]].max() / 2 for *head, thin, scene in cases if tuple(head) == key for part in (thin, ~thin)]
        height, kind, width = key
        check(f"a {kind} of {width} pixels is blurred wherever it is, {height} lines", max(left[::2]) < 0.4 and max(left[1::2]) < 0.15, f"contrast left on it {min(left[::2]):.2f} to {max(left[::2]):.2f}, beside it at most {max(left[1::2]):.2f}")


@drawn
def check_undimmed():
    """The pass that also takes the occlusion off, against the one that doesn't, of which the composite's factor is the only difference"""
    def make(undims):
        scene = Scene()
        scene.set_uniform(0.7, 6)
        scene.undims = undims
        scene.light = get_noise(21, 192, 192, 3) * 4
        scene.smoothness = np.choose((scene.x // 48) % 3, [0.6, 0.8, 1.0])
        scene.type[get_noise(22, 192, 192) < 0.2] = 2
        scene.normal = normalize(get_noise(23, 192, 192, 3) * 0.1 + [0.3, 0.2, -1])
        scene.occlusion[..., :3] = get_noise(24, 192, 192, 3) * 255
        scene.occlusion[:16, :, :3] = np.round((scene.normal[:16] * 1.01).clip(-1, 1) * 127.5 + 127.5)  # Nearly none of the light is left
        return scene
    plain, undimmed = make(False), make(True)
    yield plain, undimmed
    stored = plain.inputs[2].astype(np.float64)  # The factor is steep: with the normal as the image has it.
    z = 1 - np.abs(stored).sum(-1, keepdims=True)
    folded = (1 - np.abs(stored[..., ::-1])) * np.where(stored >= 0, 1, -1)
    normal = normalize(np.concatenate([np.where(z < 0, folded, stored), z], -1))

    def get_factor(occlusion):
        facing = np.clip(((occlusion * 2 - 1) * normal).sum(-1), 0, 1)
        return np.clip(1 - facing ** 0.7, 0, 1) ** 4
    given, left = plain.occlusion[..., :3] / 255, undimmed.out_occlusion[..., :3] / 65535
    opaque = plain.type == 1
    fits = opaque & (plain.out[..., :3].max(-1) < get_factor(given) * 60000)
    clear = fits & (get_factor(given) > 1e-3)
    error = (np.abs(undimmed.out[..., :3] * get_factor(left)[..., None] - plain.out[..., :3]) / (plain.out[..., :3] + 0.01))[clear].max()
    check("without the occlusion: the composite's factor gives the blurred light back", error < 0.01 and clear.mean() > 0.5, f"off by {error:.1e}, {clear.mean():.0%} of the pixels")
    check("the weight, the type and the occlusion stay", np.array_equal(undimmed.out_mask[fits], plain.out_mask[fits]) and np.array_equal(undimmed.out_occlusion[fits][:, :3], plain.occlusion[fits][:, :3] * np.uint16(257)))
    check("glass and water stay as they are", np.array_equal(undimmed.out_bits[~opaque], plain.out_bits[~opaque]) and np.array_equal(undimmed.out_mask[~opaque], plain.out_mask[~opaque]))
    rest = opaque & (plain.out[..., :3].max(-1) > get_factor(given) * 70000)
    check("what doesn't fit in 16 bits isn't divided, and nothing dims it", rest.any() and np.array_equal(undimmed.out_bits[rest], plain.out_bits[rest]) and (get_factor(left)[rest] == 1).all() and (undimmed.out_mask[rest][:, 0] == 255).all(), f"{rest.sum()} pixels")


@drawn
def check_odd_size():
    scenes = Scene(255, 341, screen_height=1081), Scene(341, 255, screen_height=1441)
    for scene in scenes:
        scene.set_uniform(0.6, 4, 2.0)
    yield scenes
    for scene in scenes:
        check(f"even light stays even in {scene.width} x {scene.height} pixels", np.abs(scene.lit / 2 - 1).max() < 0.004, f"off by {np.abs(scene.lit / 2 - 1).max():.1e}")


def run(executable, shaders, output, gpu, functions, extra=()):
    """Draws the scenes of all of them in one go. Returns the printed lines."""
    generators, paths = [], []
    for function in functions:
        generator = function()
        scenes = next(generator)
        flat = []
        for scene in scenes:
            scene, images = scene if isinstance(scene, tuple) else (scene, None)
            path = os.path.join(output, f"case{len(paths)}")
            scene.write(path, images)
            paths.append(path)
            flat.append((scene, path))
        generators.append((generator, flat))
    lock = os.path.join(TOOLS, "VulkanCaptureTest", "GpuLock.py")
    ran = subprocess.run([sys.executable, lock, executable, gpu, shaders, *paths], capture_output=True, text=True, env=dict(os.environ, VK_LAYER_PATH=os.path.join(os.environ["VULKAN_SDK"], "Bin")))
    for path in paths:
        os.remove(path)  # Half a gigabyte a run, and there is one for each mutation
    lines = ran.stdout.splitlines()
    if ran.returncode != 0:
        check("the passes run on the GPU, without validation errors", False, ran.stdout[-1500:] + ran.stderr[-300:])
        return lines
    for generator, flat in generators:
        for scene, path in flat:
            scene.read(path)
        next(generator, None)
    return lines


# ---- The time ----

def make_time(width, height, kind):
    scene = Scene(width, height, forward=(0, -0.45, 1), focal=height * 8 / 9, screen_height=height, repeats=60)
    points = -2 / np.minimum(scene.rays[..., 1], -0.05)
    scene.depth = points
    scene.normal[:] = [0, 1, 0]
    scene.light = np.random.default_rng(15).random((height, width, 1)) * [4, 3, 2]
    scene.distance = 0.05 * 400 ** (scene.x / width)
    scene.smoothness[:] = 0.6
    scene.undims = "without the occlusion" in kind
    if kind == "a mix":  # A third rough floor, a third mirrors and a third that reflects nothing
        block = (scene.x * 6 // width + scene.y * 4 // height) % 3
        scene.smoothness = np.choose(block, [0.65, 1.0, 0.2])
    return scene


def measure(executable, shaders, output, gpu):
    names = [(size, kind) for size in ((1920, 1080), (3840, 2160)) for kind in ("a rough floor everywhere", "a rough floor without the occlusion", "a mix")]
    def scenes(): yield [make_time(*size, kind) for size, kind in names]
    lines = [line.split() for line in run(executable, shaders, output, gpu, [scenes]) if line.startswith("time ")]
    for (size, kind), line in zip(names, lines):
        times = line[2:]
        print(f"time {size[0]}x{size[1]}, {kind}: {times[-1]} ms (prepare {times[0]}, {' '.join(times[1:-2])}, resolve {times[-2]})")


# ---- What the shader and the header say of the game ----

def check_game(spirv):
    for name in COMPOSITES:
        shader = Spirv.Shader(os.path.join(spirv, name + ".spv"))
        places = {shader.names.get(variable): (shader.decorations[variable].get(34, 0), shader.decorations[variable][33]) for variable in shader.variables if 33 in shader.decorations.get(variable, {})}
        check(f"{name} has the five images at the bindings of BLUR_SOURCES", all(places.get(source) == (0, binding) for source, binding in SOURCES.items()))
        offsets = {}
        for variable, (pointer, _) in shader.variables.items():
            decorations = shader.decorations.get(variable, {})
            if (decorations.get(34, 0), decorations.get(33)) == (0, 0):
                block = shader.types[pointer][1][1]
                offsets = {shader.member_names.get((block, i)): shader.offsets[block, i] for i in range(len(shader.types[block][1]))}
        found = {member: offsets.get(member) for member in VIEW}
        check(f"{name} has the view's constants where TracedCompositeView has them", found == VIEW, f"{found}")
    with open(os.path.join(LUMA2, "Source", "Games", "DOOM Eternal", "ReflectionsBlur.hpp"), encoding="utf-8") as file:
        header = file.read()
    listed = re.search(r"BLUR_SOURCES = \{\{(.*?)\}\};", header).group(1)
    check("BLUR_SOURCES are these", [tuple(map(int, pair)) for pair in re.findall(r"\{(\d+), (\d+)\}", listed)] == [(0, binding) for binding in SOURCES.values()])


MUTATIONS = {
    "a wider lobe": ("return 1.8 * alpha", "return 2.5 * alpha"),
    "a narrower lobe": ("return 1.8 * alpha", "return 1.2 * alpha"),
    "roughness for alpha": ("const float alpha = sqr(GetRoughness(surface.smoothness))", "const float alpha = GetRoughness(surface.smoothness)"),
    "no distance": ("GetLobe(sqrt(squareAlpha)) * surface.reach", "GetLobe(sqrt(squareAlpha))"),
    "a reach without the surface's distance": ("-reflection.a / (-reflection.a + length(position))", "saturate(-reflection.a)"),
    "a round lobe": ("(deviation * shortScale)", "deviation"),
    "a lobe that is as narrow as its cosine": ("(deviation * shortScale)", "(deviation * abs(cosine))"),
    "a step before the blocks that is only as wide as the lobe's shape": ("BlockVariance > 0.0 ? limited.xy : min(covariance.xy, MaxVariance)", "limited.xy"),
    "blocks of the middle's surface alone": ("if (packed.y == 0 || GetPlaneSimilarity(", "if (packed.y == 0 || 1.0 + GetPlaneSimilarity("),
    "blocks of the front surface alone": ("((id.x + id.y) & 1) == 0 ? 1.0 : -1.0", "1.0"),
    "the axes swapped": ("sqr(longAxis) + sqr(shortAxis)", "sqr(longAxis.yx) + sqr(shortAxis.yx)"),
    "half of the steps' variance": ("0.0, square * 0.5);", "0.0, square * 0.25);"),
    "steps that don't leave out what the others do": ("variance - (square - 1.0) / 6.0", "variance"),
    "a blur of mirrors": ("sqr(alpha) - sqr(mirrorAlpha)", "sqr(alpha)", "MinVariance = 0.1", "MinVariance = 0.0"),
    "no test of the plane": ("float similarity = GetPlaneSimilarity(center, other, offset);", "float similarity = center.surface.depth * other.depth > 0.0 ? 1.0 : 0.0;"),
    "no test of the normals": ("similarity *= exp2(", "similarity *= 1.0 + 0.0 * exp2("),
    "no test of the smoothness": ("similarity *= saturate(2.0 - abs(GetRoughness(other.smoothness) - center.roughness) * (1.0 / 0.07));", ""),
    "the weapon with the scene": ("center.surface.depth * other.depth > 0.0 ? GetPlaneWeight", "true ? GetPlaneWeight"),
    "the pixel's own distance alone": ("weights[i] * share * GetSimilarity", "weights[i] * GetSimilarity"),
    "any type": ("return uint(mask.y * 255.0 + 0.5) == 1;", "return mask.y > 0.0;"),
    "the light with its weight": ("GetValidLight(ReflectionsMap.Load(int3(pixel, 0)).rgb) / surfaceWeight", "GetValidLight(ReflectionsMap.Load(int3(pixel, 0)).rgb)", "blurred.rgb * surfaceWeight", "blurred.rgb"),
    "the coverage with its weight": ("saturate(ReflectionsMaskMap.Load(int3(pixel, 0)).x / surfaceWeight)", "ReflectionsMaskMap.Load(int3(pixel, 0)).x", "saturate(blurred.a) * surfaceWeight", "saturate(blurred.a)"),
    "the coverage as it was": ("mask.x = saturate(blurred.a) * surfaceWeight;", ""),
    "NaN and negative light": ("return light >= 0.0 ? min(light, 65504.0) : 0.0;", "return light;"),
    "pixels without a ray as misses": ("|| !(reflection.a < 0.0) ", "", "reflection.a <= -NoHit ? 1.0", "reflection.a <= -NoHit || reflection.a >= 0.0 ? 1.0"),
    "each axis with its own limit": ("covariance = float3(BlockVariance > 0.0 ? limited.xy : min(covariance.xy, MaxVariance), limited.z);", "covariance.xy = min(max(covariance.xy, BlockVariance > 0.0 ? MinSmallVariance : 0.0), MaxVariance);"),
    "small images without a least blur": ("BlockVariance > 0.0 ? MinSmallVariance : 0.0", "0.0"),
    "a block's own width on top": ("max(covariance.xy - BlockVariance, 0.0)", "covariance.xy"),
    "the small images at once": ("saturate((largest - MaxVariance) / (MinSmallVariance * BlockSize * BlockSize - MaxVariance))", "(largest > MaxVariance ? 1.0 : 0.0)"),
    "the small images alone": ("const float part = smallPart * saturate(found * 10.0);", "const float part = saturate(found * 10.0);", "smallPart > 0.0", "true"),
    "no small images": ("const float part = smallPart * saturate(found * 10.0);", "const float part = 0.0;"),
    "blocks as they are": ("0.5 * sqr(0.5 - inBlock), 0.75 - sqr(inBlock), 0.5 * sqr(0.5 + inBlock)", "0.0, 0.0, 1.0, 1.0, 0.0, 0.0"),
    "blocks that don't overlap": ("BlockSize == 2 ? 1 : 0", "0"),
    "a block's middle pixel alone": ("const float weight = GetSimilarity(center, other, pixel - chosen)", "const float weight = all(pixel == chosen) * GetSimilarity(center, other, pixel - chosen)"),
    "a block's light from any surface": ("GetSimilarity(center, other, pixel - chosen)", "1.0"),
    "the way back from any surface": ("* GetSimilarity(center, surface, (other + 0.5) * BlockSize - (pixel + 0.5));", ";"),
    "far light in a block of near hits spreads": ("min(other.reach, center.surface.reach) * weight;", "other.reach * weight;"),
    "an ellipse without its slant": ("const float slant = clamp(", "const float slant = 0.0 * clamp("),
    "an ellipse that slants the other way": ("const float slant = clamp(", "const float slant = -clamp("),
    "two neighbours twice": ("int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, -1)", "int2(1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, -1)"),
    "another type in the mask": ("mask = ReflectionsMaskMap.Load(int3(pixel, 0));\n   const uint2", "mask = ReflectionsMaskMap.Load(int3(pixel, 0)) * float2(1.0, 2.0);\n   const uint2"),
    "a plane's normal with a wrong offset": ("* (255.0 / 127.0) - 1.0)", "* (255.0 / 127.0) - 0.8)"),
    "a neighbour's normal without its lower half": ("saturate(-normal.z)", "0.0"),
    "the game's light in the small images": ("pixel, BlockVariance == 0.0)", "pixel, true)"),
    "the game's light after a step": ("other.smoothness, BlockSize == 2)", "other.smoothness, true)"),
    "the occlusion left on the reflections": ("[branch] if (IsOpaque(mask))", "[branch] if (false)"),
    "the occlusion off glass and water too": ("[branch] if (IsOpaque(mask))", "[branch] if (true)"),
    "the occlusion by the plane's normal": ("GetNormal(WorldNormalMap.Load(", "GetNormal(WorldNormalMap.Load(-"),
    "no distance in the output": ("reflection.rgb = GetValidLight(reflection.rgb);", "reflection = float4(GetValidLight(reflection.rgb), 0.0);"),
}


def take():
    taken = results[:]
    results.clear()
    return taken


def compile_mutation(text, replaced, folder, original):
    os.makedirs(folder)
    with open(os.path.join(original, FILE), encoding="utf-8") as source:
        code = source.read()
    for old, new in zip(replaced[::2], replaced[1::2]):
        assert code.count(old) == 1, f"{text}: {code.count(old)} x {old}"
        code = code.replace(old, new)
    with open(os.path.join(folder, FILE), "w", encoding="utf-8") as target:
        target.write(code)
    compile_ours(folder, folder, (0,))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("spirv")
    parser.add_argument("--gpu", default="nvidia", choices=("nvidia", "amd"))
    parser.add_argument("--shader", default=GAME)
    parser.add_argument("--mutations", action="store_true")
    parser.add_argument("--time", action="store_true")
    parser.add_argument("--quiet", action="store_true", help="only what fails")
    arguments = parser.parse_args()
    failures = []
    with tempfile.TemporaryDirectory() as output:
        with concurrent.futures.ThreadPoolExecutor(1) as pool:
            build = pool.submit(Native.run, output, [os.path.join(HERE, "ReflectionsBlurCheck.cpp")], game="DOOM Eternal")
            compile_ours(arguments.shader, output)
            check_game(arguments.spirv)
            failed, printed = build.result()
        executable = os.path.join(output, "ReflectionsBlurCheck.exe")
        check("ReflectionsBlurCheck.cpp builds without warnings", failed is not None, printed if failed is None else "")
        if failed is not None:
            lines = run(executable, output, output, arguments.gpu, CHECKS)
            for line in lines:
                if line.lstrip().startswith(("ok", "PASS", "FAIL")):
                    check("C++: " + line.strip(), "FAIL" not in line)
        taken = take()
        for passed, name, detail in taken:
            if not passed or not arguments.quiet:
                print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + str(detail).strip() if detail else ''}")
            failures += [] if passed else [name]
        print(f"{len(taken)} checks, {len(failures)} failures")
        if arguments.time and failed is not None:
            measure(executable, output, output, arguments.gpu)
        if arguments.mutations and not failures:
            with concurrent.futures.ThreadPoolExecutor(6) as pool:
                folders = {text: os.path.join(output, f"mutation{i}") for i, text in enumerate(MUTATIONS)}
                list(pool.map(lambda text: compile_mutation(text, MUTATIONS[text], folders[text], arguments.shader), MUTATIONS))
            for text, folder in folders.items():
                run(executable, folder, folder, arguments.gpu, CHECKS)
                caught = [name for passed, name, _ in take() if not passed]
                print(f"{'ok  ' if caught and 'validation' not in caught[0] else 'FAIL'} mutation, {text}: {len(caught)} checks fail{', first: ' + caught[0] if caught else ''}")
                failures += [] if caught else [text]
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
