"""What DOOM Eternal gives its directional occlusion, and the game's shaders and Luma's run on it on the GPU (DoomAoCheck's GpuRun.cpp). In meters."""
import copy
import dataclasses
import os
import struct
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomAoCheck"))
import Ao  # noqa: E402

F32 = np.float32
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME, CORE = Ao.GAME.replace("DOOM 2016", "DOOM Eternal"), Ao.CORE
HEADER = os.path.join(LUMA2, "Source", "Games", "DOOM Eternal", "AmbientOcclusion.hpp")
SHADER = os.path.join(GAME, "Luma_DoomEternal_AO.hlsl")
RGBA16F = 97
# A frame of the game (images_before_raw.json): the depth with near 1 is NEAR / view depth - INFINITY
Z_ROW = F32(-1.00001), F32(-0.0600004)
NEAR, INFINITY = float(-Z_ROW[1]), float(-1 - Z_ROW[0])
WEAPON_END, WEAPON_BIAS, WEAPON_Y = 0.769235, 0.2, 2.21874 / 1.24481  # The gun's projection is narrower than the world's, which is 1.24481
VISIBLE_DISTANCE = 10000.0
RADIUS = 0.7  # "r_SSDORadius"
GENERATORS = {"low": ("9CBF7A73", 4, 2.5), "medium": ("E16AF1A5", 8, 2.0), "high": ("84BF7890", 16, 1.5)}  # Rays, and the exponent of how they get shorter
TEMPORAL = "39ADDD18"
DOWNSAMPLE = "10141B7F"  # AMD's, 0xE107C3AA, only differs in the extension for its subgroups, which GpuRun doesn't enable
SET_1 = 16  # The game's second descriptor set goes behind its first one, as GpuRun has only one
# Of a live frame at the high quality (2027-01-01, 0x84BF7890's set 1 b1)
LIVE_RAYS = np.array([[0.35, 0.35, 0.99812, 0.0612913], [-0.190516, 0.190516, 0.966984, 0.254837], [0.123744, -0.123744, 0.898687, 0.43859], [-0.0885438, -0.0885438, 0.795855, 0.605488], [0.0952579, 0, 0.662438, 0.749117],
                      [-0.0755929, 0, 0.503564, 0.863958], [0, 0.0618718, 0.325338, 0.945598], [0, -0.0518519, 0.13461, 0.990899], [0.0169421, 0.0409019, -0.0612914, 0.99812], [-0.0146852, 0.0354531, -0.254837, 0.966984],
                      [0.0128883, -0.0311151, -0.43859, 0.898687], [-0.0114302, -0.0275949, -0.605488, 0.795855], [0.0260926, 0.00578459, -0.749117, 0.662438], [-0.0235273, 0.00521588, -0.863958, 0.503564],
                      [0.0213565, -0.00473462, -0.945598, 0.325338], [-0.0195001, -0.00432306, -0.990899, 0.13461]])


def get_rays(exponent):
    """As the executable fills them (0x1C70CE0): UV offsets, and the 16 directions that they are mirrored at"""
    signs = np.array([[1, 1], [-1, 1], [1, -1], [-1, -1]])
    eighth, steep = np.pi / 8, 1.3526301
    directions = np.concatenate([signs * np.sqrt(0.5), [[1, 0], [-1, 0], [0, 1], [0, -1]], signs * [np.sin(eighth), np.cos(eighth)], signs * [np.sin(steep), np.cos(steep)]])
    lengths = ((2 * RADIUS) ** (1 / exponent) / (np.arange(16) + 2)) ** exponent
    angles = (np.arange(16) / 16 + 0.019521875) * np.pi
    return np.pad(np.column_stack([directions * lengths[:, None], np.cos(angles), np.sin(angles)]), ((0, 48), (0, 0))).astype(F32)


def to_raw(depth):
    """The depth buffer's, 0 in the sky"""
    return np.clip(NEAR / depth - INFINITY, 0, 1).astype(F32)


def get_vertical_fov(horizontal, aspect=16 / 9):
    """In degrees. The game's setting is the horizontal one of a 16:9 screen."""
    return np.degrees(2 * np.arctan(np.tan(np.radians(horizontal) / 2) / aspect))


def make_camera(size, fov=90, **changes):
    return Ao.Camera(size, fov=get_vertical_fov(fov), **changes)


# ---- Scenes ----

@dataclasses.dataclass
class Scene:
    """depth: the view's in meters, infinite in the sky. normals: in view space, which looks down -z. gun: its pixels. velocity: current - previous UV of what moves on its own, 1 elsewhere."""
    camera: Ao.Camera
    depth: np.ndarray
    normals: np.ndarray
    gun: np.ndarray = None
    velocity: np.ndarray = None
    visible_distance: float = VISIBLE_DISTANCE

    def __post_init__(self):
        self.size = self.depth.shape[::-1]
        self.sky = ~(self.depth < 5000)
        if self.gun is None:
            self.gun = np.zeros(self.depth.shape, bool)
        self.world_normals = np.pad(self.normals @ self.camera.view_to_world.T, ((0, 0), (0, 0), (0, 1))).astype(F32)


traced_scenes = {}


def trace(camera, size, planes=(), boxes=(), spheres=(), gun=()):
    """As Ao.trace, whose near plane of 0.1 is above the game's 0.06. gun: spheres, in front of the world as the depth buffer with its bias has it. Each
    scene is traced once, for both cards."""
    key = repr((sorted(vars(camera).items()), size, planes, boxes, spheres, gun))
    if key not in traced_scenes:
        traced_scenes[key] = trace_new(camera, size, planes, boxes, spheres, gun)
    return copy.copy(traced_scenes[key])


def trace_new(camera, size, planes, boxes, spheres, gun):
    traced = Ao.trace(camera, size, planes, boxes, spheres)
    depth, normals, is_gun = np.where(traced.depth < Ao.FAR, traced.depth, np.inf), traced.normals, np.zeros(traced.depth.shape, bool)
    if gun:
        narrow = copy.copy(camera)
        narrow.x, narrow.y = camera.x / WEAPON_Y, camera.y / WEAPON_Y
        own = Ao.trace(narrow, size, arms=gun)
        is_gun = own.arms & (to_raw(own.depth) + WEAPON_BIAS > to_raw(depth))
        depth, normals = np.where(is_gun, own.depth, depth), np.where(is_gun[..., None], own.normals, normals)
    return Scene(camera, depth, normals, is_gun)


EYES = 1.7
FLOOR = (0, 1, 0), -EYES
# A barrel, its body and a hand, from 0.18 to 0.72 m in front of the camera
GUN = [((0.065 + 0.03 * t, -0.045 - 0.02 * t, -0.68 + 0.36 * t), 0.018 + 0.012 * t) for t in np.linspace(0, 1, 13)] + [((0.1, -0.07, -0.3), 0.035), ((0.085, -0.1, -0.36), 0.028), ((0.06, -0.085, -0.42), 0.02), ((0.12, -0.09, -0.24), 0.035)]


def make_crates(distance):
    """Crates of a meter and less on the floor, a wall a meter behind: everything about `distance` away"""
    return [FLOOR, ((0, 0, 1), -distance - 1.5)], [((-1.0, 0.5 - EYES, -distance), (0.5, 0.5, 0.5), 0.5), ((0.3, 0.3 - EYES, -distance + 0.4), (0.3, 0.3, 0.3), 0.2), ((-0.95, 1.25 - EYES, -distance), (0.25, 0.25, 0.25), 0.9), ((1.5, 0.8 - EYES, -distance - 0.6), (0.5, 0.8, 0.5), 0.1)]


def make_scenes(size, *names, fov=90, camera=None):
    """Rooms, and the crates at a distance ("crates 4"). names: only those"""
    camera = camera or make_camera(size, fov)
    back = lambda distance: ((0, 0, 1), -distance)
    wall = (1, 0, 0), -3.0
    scenes = {
        "corridor": lambda: trace(camera, size, [FLOOR, back(10), wall, ((-1, 0, 0), -3.2), ((0, -1, 0), -1.5)]),
        "columns": lambda: trace(camera, size, [FLOOR, back(9)], [((x, 0, -z), (0.22, 4, 0.22), 0.4) for x, z in ((-2.5, 7), (-1, 8), (0.6, 6.5), (2.3, 7.5))]),
        "stairs": lambda: trace(camera, size, [FLOOR, back(9)], [((0, -EYES + 0.085 * i, -3.5 - 0.3 * i), (2, 0.085 * i + 0.001, 0.15), 0) for i in range(1, 15)]),
        "spheres": lambda: trace(camera, size, [FLOOR, back(8)], spheres=[((-1.6, 0.7 - EYES, -5), 0.7), ((0, 1.0 - EYES, -6.3), 1.0), ((1.3, 0.4 - EYES, -4), 0.4), ((2.1, 0.3 - EYES, -4.4), 0.3)]),
        # Bars and wires about a pixel wide
        "fence": lambda: trace(camera, size, [FLOOR, back(7)], [((x, 0.7 - EYES, -5), (0.015, 0.7, 0.015), 0.3) for x in np.arange(-3, 3.1, 0.25)] + [((0, y - EYES, -4.97), (3.2, 0.01, 0.01), 0) for y in (0.5, 1.1)]),
        "gun": lambda: trace(camera, size, [FLOOR, back(12)], gun=GUN),
    }
    return {name: scenes[name]() if name in scenes else trace(camera, size, *make_crates(float(name.split()[1]))) for name in names or [*scenes, "crates 4"]}


# ---- The game's passes ----

def move_bindings(path, output):
    """The game's shader with its second descriptor set behind the first one"""
    with open(path, "rb") as file:
        data = file.read()
    words, position, sets = list(struct.unpack(f"<{len(data) // 4}I", data)), 5, {}
    bindings = {}
    while position < len(words):
        if words[position] & 0xFFFF == 71 and words[position + 2] in (33, 34):
            (bindings if words[position + 2] == 33 else sets)[words[position + 1]] = position + 3
        position += words[position] >> 16
    for variable, place in sets.items():
        if words[place] == 1:
            words[place] = 0
            words[bindings[variable]] += SET_1
    with open(output, "wb") as file:
        file.write(struct.pack(f"<{len(words)}I", *words))


class Frame:
    """A scene's inputs as the game binds them. half: the occlusion's size, rounded down without it."""

    def __init__(self, scene, half=None, index=0):
        self.scene, self.size, self.index = scene, scene.size, index
        self.half = half or tuple(side // 2 for side in scene.size)
        x, y = scene.camera.x, scene.camera.y
        rows = [[*row, origin] for row, origin in zip(scene.camera.view_to_world, scene.camera.origin)]
        slope = 1 / Z_ROW[1]
        # projectionMatrixZ and Y, renderViewSize, ssdoParms2, packedInverseProjection0 and 1, frameNumber, inverseViewMatrixX to Z, the weapon's
        self.constants = np.array([[0, 0, *Z_ROW], [0, 1 / y, 0, 0], [*self.size, 0, 0], [0, 0, scene.visible_distance, 0], [2 * x, -2 * y, -x, y], [slope, F32(INFINITY / NEAR) - slope, -1, 0], [index, 0, 0, 0], *rows, [WEAPON_END, WEAPON_BIAS, 0, 0]], F32)
        self.levels = None

    def add_to(self, job):
        """The depth, with the gun's bias, and the geometry's ids"""
        scene = self.scene
        raw = to_raw(scene.depth) + np.where(scene.gun, F32(WEAPON_BIAS), F32(0))
        texels = {"depth": raw, "ids": np.where(scene.gun, 0, 1)}
        if scene.velocity is not None:
            texels["velocity"] = scene.velocity
        self.depth, self.ids = job.image(Ao.R32F, texels["depth"]), job.image(Ao.R8, texels["ids"])
        self.velocity = job.image(Ao.RG16F, texels["velocity"]) if scene.velocity is not None else None
        self.normals = job.image(Ao.RGBA32F, scene.world_normals)

    def pad(self, *rows, size=288):
        return np.concatenate([np.ravel(row).astype(F32) for row in rows]).tobytes().ljust(size, b"\0")


def run_downsample(job, frame, shader):
    """The game's: the farthest of each 2x2, without the gun's bias, and the smaller images that its rays read"""
    half = frame.half
    sizes = [half, half, tuple((side + 1) // 2 for side in half), *[tuple(-(-side // 16) for side in half)] * 3]
    images = [job.image(form, size=size) for form, size in zip((Ao.R32F, Ao.R16F, Ao.R16F, *[Ao.R32F] * 3), sizes)]
    view = job.buffer(frame.pad(frame.constants[:3], frame.constants[10, :2]))
    texel = [1 / side for side in frame.size]
    job.run((shader, "main"), [-(-side // 16) for side in half], {0: ("U", view), 1: ("U", job.buffer(bytes(1024))), 2: ("T", frame.depth), 3: ("S", 1), SET_1: ("U", job.buffer(F32([*texel, *texel]).tobytes())), SET_1 + 1: ("T", frame.ids)}
            | {SET_1 + 2 + i: ("I", image) for i, image in enumerate(images)})
    frame.levels = images[:3]


def run_game(job, frame, shaders, quality, frames=24, last=8, copy_shader=None, start=0.5):
    """The game's occlusion and its temporal pass over some frames of a still scene. Returns the last ones' images: RGBA8 as the game has them, or with
    "copy_cs" RGBA16F as the mod makes them. start: what the history has first. 8 bits never forget it: they stop a step or two away from the new image."""
    form = RGBA16F if copy_shader else Ao.RGBA8
    shader, _, exponent = GENERATORS[quality]
    half, size = frame.levels[0], frame.half
    groups = [-(-side // 8) for side in size]
    instance = job.buffer(F32([1 / size[0], 1 / size[1]] * 2).tobytes())
    rays, lights = job.buffer(get_rays(exponent).tobytes()), job.buffer(bytes(1024))
    temporal = np.zeros(48, F32)
    temporal[:12], temporal[12:14] = frame.constants[:3].ravel(), frame.constants[10, :2]
    temporal[34:38] = 1000, 0.75, 4, 0.3  # The bilateral's depth, deviations, luminance's scale, blend ratio
    temporal = job.buffer(temporal.tobytes())
    raw = job.image(form, size=size)
    gray = np.full((*size[::-1], 4), start)
    history, results = job.image(Ao.RGBA32F if copy_shader else form, gray), []
    if copy_shader:  # GpuRun has no halves to begin with
        gray, history = history, job.image(form, size=size)
        job.luma((copy_shader, "copy_cs"), groups, job.buffer(bytes(16)), [gray], [(history,)])
    for index in range(frames):
        constants = frame.constants.copy()
        constants[6, 0] = index
        bindings = {0: ("U", job.buffer(constants.tobytes().ljust(288, b"\0"))), 1: ("U", lights), 2: ("T", half), 3: ("S", 0), 4: ("T", frame.levels[2]), SET_1: ("U", instance), SET_1 + 1: ("U", rays), SET_1 + 2: ("I", raw)}
        job.run((shaders[shader], "main"), groups, bindings | ({} if quality == "low" else {5: ("T", frame.levels[1])}))
        result = job.image(form, size=size)
        job.run((shaders[TEMPORAL], "main"), groups, {0: ("U", temporal), 1: ("U", lights), 2: ("S", 0), 3: ("T", half), 4: ("S", 1), SET_1: ("U", instance), SET_1 + 1: ("T", raw), SET_1 + 2: ("T", history), SET_1 + 3: ("I", result)})
        history = result
        results.append(result)
    return results[-last:]


# ---- Luma's passes ----

METHODS = "XeGTAO", "GTVBAO"  # AmbientOcclusion's, after Vanilla


@dataclasses.dataclass(frozen=True)
class Tuning:
    """radius, gun, power and thickness: of the method's own. falloff and quality: -1 for the mod's"""
    radius: float = 1.0
    gun: float = 1.0
    power: float = 1.0
    falloff: float = -1.0
    quality: int = -1
    thickness: float = 1.0


def make_inputs(program, folder, frames, tuning=Tuning(), method="XeGTAO"):
    """What AmbientOcclusion.hpp and Core's XeGTAO make of a row of frames. An item is the name of a fallback where there's nothing."""
    source, target = os.path.join(folder, "frames"), os.path.join(folder, "inputs")
    with open(source, "wb") as file:
        for frame in frames:
            file.write(frame.constants.tobytes()[:168] + struct.pack("<6I5f2i", *frame.half, *frame.size, frame.scene.velocity is not None, frame.index, tuning.radius, tuning.gun, tuning.power, tuning.thickness, tuning.falloff, tuning.quality, METHODS.index(method) + 1))
    ran = subprocess.run([program, source, target], capture_output=True, text=True)
    assert ran.returncode == 0, ran.stdout
    with open(target, "rb") as file:
        data = file.read()
    lut, stride, position, inputs = np.frombuffer(data[-8192:], np.uint16).reshape(64, 64), 112 + 176, 0, []
    for line in ran.stdout.splitlines():
        words = line.split(" ", 1)
        if words[0] == "fallback":
            inputs.append(words[1])
            continue
        width, height, passes, noise, reset = map(int, line.split())
        inputs.append(Ao.Inputs((width, height), passes, noise, reset, data[position:position + 112], data[position + 112:position + stride], lut))
        position += stride
    return inputs


class Luma:
    """The mod's passes with Core's between them, in DrawAmbientOcclusion's order"""

    def __init__(self, job, shaders, size, lut, history=None, method="XeGTAO"):
        """history: another one's, which goes on at this size"""
        self.job, self.shaders, self.size, self.method = job, shaders, size, method
        self.module = Ao.Module(job, size, lut)
        self.last = history.module.history if history else None
        self.images = {name: job.image(form, size=size) for name, form in (("depth", Ao.R32F), ("normals", RGBA16F), ("motion", Ao.RG16F), ("visibility", Ao.R16F))}

    def groups(self, size=None):
        return [(side + 7) // 8 for side in size or self.size]

    def run(self, frame, inputs, runs_inputs=True):
        """Returns the image for the game's shaders"""
        job, images = self.job, self.images
        own = job.buffer(inputs.constants)
        if runs_inputs:
            job.luma((self.shaders["inputs_cs"], "inputs_cs"), self.groups(), own, [frame.levels[0], frame.ids, self.module.no_velocity if frame.velocity is None else frame.velocity], [(images["depth"],), (images["normals"],), (images["motion"],)])
        if self.last:
            own_history, self.module.history = self.module.history, list(self.module.history)
            self.module.history[(inputs.noise + 1) % 2] = self.last[(inputs.noise + 1) % 2]
        Ao.run_core(job, self.shaders, inputs, self.method == "GTVBAO", images, self.module)
        if self.last:
            self.module.history, self.last = own_history, None
        return self.encode(images["visibility"], images["normals"], own)

    def encode(self, visibility, normals, own, form=RGBA16F):
        """form: RGBA8 where the mod couldn't widen the game's image"""
        result = self.job.image(form, size=self.size)
        self.job.luma((self.shaders["encode_cs"], "encode_cs"), self.groups(), own, [visibility, normals], [(result,)])
        return result


def run_consumer(job, shaders, images, normals, size, corners=False):
    """The mean of what the game's shaders multiply their light with"""
    constants = job.buffer(np.uint32(size).tobytes() + F32(1 / len(images)).tobytes() + np.uint32(corners).tobytes())
    last = job.image(Ao.R32F, np.zeros((1, 1)))
    for image in images:
        result = job.image(Ao.R32F, size=size)
        job.luma((shaders["consume_cs"], "consume_cs"), [(side + 7) // 8 for side in size], constants, [image, normals, last], [(result,)])
        last = result
    return last


def run_copy(job, shaders, image):
    size = job.images[image][1]
    result = job.image(Ao.RGBA32F, size=size)
    job.luma((shaders["copy_cs"], "copy_cs"), [(side + 7) // 8 for side in size], job.buffer(bytes(16)), [image], [(result,)])
    return result


def compile_shaders(output, development=0, mutated=None, names=None, source=SHADER):
    """{entry or name: SPIR-V's path without ".spv"}, as Core compiles its own shaders for Vulkan, with warnings as failures. mutated: a folder whose files come before the repository's. Raises what the compiler says."""
    core, own = os.path.join(CORE, "Core", "Luma_XeGTAO.hlsl"), os.path.join(HERE, "EternalAoCheck.hlsl")
    normals = ["INPUT_NORMALS=1"]
    sources = {entry: (source, entry, []) for entry in ("inputs_cs", "encode_cs")} | {entry: (own, entry, []) for entry in ("consume_cs", "copy_cs")} | {entry: (core, entry, normals) for entry in ("prefilter_depths16x16_cs", "main_pass_cs", "gtvbao_main_pass_cs")}
    sources |= {"temporal_pass_cs": (core, "temporal_pass_cs", ["XE_GTAO_TEMPORAL=1"]), "denoise": (core, "denoise_pass_cs", []), "final": (core, "denoise_pass_cs", ["XE_GTAO_FINAL_APPLY=1"])}
    folders = [folder for folder in (mutated, GAME, CORE) if folder]
    jobs = {}
    for name, (file, entry, defines) in sources.items():
        if names and name not in names:
            continue
        path = os.path.join(output, f"{name}{development}")
        command = [os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe"), "-T", "cs_6_0", "-E", entry, "-HV", "2018", "-O3", "-WX", "-spirv", "-fspv-target-env=vulkan1.0", *(part for folder in folders for part in ("-I", folder)), file, "-Fo", path + ".spv",
                   "-fvk-b-shift", str(Ao.CBUFFER), "0", "-fvk-s-shift", str(Ao.SAMPLER), "all", "-fvk-u-shift", str(Ao.UAV), "all", "-fspv-use-unknown-image-format"]
        for define in ["_VULKAN=1", "_D3D11=0", "_D3D12=0", f"DEVELOPMENT={development}", "TEST=0", *defines] + [f"LUMA_{cbuffer}_CB_INDEX=b{slot}, space7" for cbuffer, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]:
            command += ["-D", define]
        jobs[name] = path, subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for name, (path, job) in jobs.items():
        messages = job.communicate()[0]
        if job.returncode:
            raise RuntimeError(f"{name}: {messages[:800]}")
    return {name: path for name, (path, _) in jobs.items()}


def prepare_game(folder, output):
    """{hash: the path of the game's shader for GpuRun}"""
    found = {}
    for shader in (*(generator[0] for generator in GENERATORS.values()), TEMPORAL, DOWNSAMPLE):
        found[shader] = os.path.join(output, shader)
        move_bindings(os.path.join(folder, shader + ".cs.spv"), found[shader] + ".spv")
    return found
