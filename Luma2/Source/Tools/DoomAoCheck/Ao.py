"""Scenes with the inputs that DOOM (2016) gives its SSDO, and the game's shaders and Luma's run on them on the GPU (GpuRun.cpp)"""
import os
import subprocess

import numpy as np

F32 = np.float32
HERE = os.path.dirname(os.path.abspath(__file__))
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "DOOM 2016", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
LOCK = os.path.join(LUMA2, "Source", "Tools", "VulkanCaptureTest", "GpuLock.py")
CBUFFER, SAMPLER, UAV = 48, 64, 96  # Where Core moves b0, s0 and u0 (Compiler::OWN_SPIRV_*_SHIFT)
R8, RG8, RG8_SNORM4, R16U, R16F, RG16F, R11F, R32F, RGBA32F, RGBA8, RG16U = 9, 16, 38, 74, 76, 83, 122, 100, 109, 37, 81
# Type, channels and what 1 is in a normalized one
LAYOUTS = {R8: (np.uint8, 1, 255), RG8: (np.uint8, 2, 255), RG8_SNORM4: (np.int8, 4, 127), R16U: (np.uint16, 1, None), R16F: (np.float16, 1, None), RG16F: (np.float16, 2, None), R32F: (F32, 1, None), RGBA32F: (F32, 4, None),
           RGBA8: (np.uint8, 4, 255), RG16U: (np.uint16, 2, None), R11F: (np.uint32, 1, None)}
NEAR, FAR = 3.0, 72000.0
Z_ROW = (-FAR / (FAR - NEAR), -FAR * NEAR / (FAR - NEAR))
VISIBLE_DISTANCE = 10000.0  # "occlusionMaxViewDistance"'s default
RADII = (12.8, 64.0, 1.0, 4.0)  # The r_SSDO* defaults: inner and outer, then the arms'


class Job:
    """What a GpuRun does. An image is made from an array (its texels), or from a size."""

    def __init__(self, folder):
        self.folder, self.lines, self.images, self.reads, self.shaders = folder, [], [], [], {}
        self.buffers = 0

    def _path(self, name):
        return os.path.join(self.folder, name)

    def image(self, form, texels=None, size=None, mips=1):
        path = "-"
        if texels is not None:
            size = (texels.shape[1], texels.shape[0])
            path = self._path(f"image{len(self.images)}")
            kind, channels, scale = LAYOUTS[form]
            texels = np.asarray(texels).reshape(size[1], size[0], channels)
            (np.rint(texels * scale) if scale else texels).astype(kind).tofile(path)
        self.lines.append(f"image {size[0]} {size[1]} {mips} {form} {path}")
        self.images.append((form, size))
        return len(self.images) - 1

    def buffer(self, data):
        path = self._path(f"buffer{self.buffers}")
        with open(path, "wb") as file:
            file.write(data)
        self.lines.append(f"buffer {path}")
        self.buffers += 1
        return self.buffers - 1

    def run(self, shader, groups, bindings):
        """shader: (path without ".spv", entry). bindings: {binding: (kind, index[, mip])}"""
        if shader not in self.shaders:
            self.shaders[shader] = len(self.shaders)
            self.lines.append(f"shader {shader[0]} {shader[1]}")
        parts = [f"{binding} {kind} {index} {mip[0] if mip else 0}" for binding, (kind, index, *mip) in bindings.items()]
        self.lines.append(f"pass {self.shaders[shader]} {groups[0]} {groups[1]} " + " ".join(parts))

    def luma(self, shader, groups, constants, sources, outputs):
        """A pass as Draw::Vulkan::DispatchCompute binds it. sources: images, None without one. outputs: (image, mip)."""
        bindings = {CBUFFER: ("U", constants), SAMPLER: ("S", 0), SAMPLER + 1: ("S", 1)}
        bindings |= {i: ("T", source) for i, source in enumerate(sources) if source is not None}
        bindings |= {UAV + i: ("I", *output) for i, output in enumerate(outputs)}
        self.run(shader, groups, bindings)

    def mark(self):
        self.lines.append("mark")

    def read(self, image):
        self.reads.append(image)
        self.lines.append(f"read {image} {self._path(f'read{image}')}")

    def execute(self, program, gpu, repeats=1, validates=False):
        """{image: its texels}, times between the marks"""
        path = self._path("job")
        with open(path, "w") as file:
            file.write(f"repeat {repeats}\n" + "\n".join(self.lines))
        command = [program, path, gpu, *(["validate"] if validates else [])]
        if "LUMA_GPU_LOCK" not in os.environ:
            command = ["python", LOCK, *command]
        ran = subprocess.run(command, capture_output=True, text=True, env=dict(os.environ, VK_LOADER_LAYERS_DISABLE="~implicit~"))
        if ran.returncode == 99:
            raise SystemExit(f"Not run: {ran.stdout.strip()}")
        assert ran.returncode == 0, ran.stdout[-3000:] + ran.stderr
        found = {}
        for image in self.reads:
            form, size = self.images[image]
            kind, channels, scale = LAYOUTS[form]
            texels = np.fromfile(self._path(f"read{image}"), kind).reshape(size[1], size[0], channels)
            found[image] = (texels.astype(F32) / scale if scale else texels if form == R11F else texels.astype(F32)).squeeze()
        return found, [float(time) for time in ran.stdout.split()]


# ---- Scenes ----

def get_kernel():
    """The SSDO's rays (0x1873EB0 in the executable): 8 for the outer radius, 4 for the inner one, z is the normal"""
    seed, rays = 0, []
    for count in (8, 4):
        for i in range(count):
            values = []
            for _ in range(3):
                seed = (seed * 0x19660D + 0x3C6EF35F) & 0xFFFFFFFF
                values.append((seed >> 10 & 0x7FFF) / 32767)
            ray = np.array([values[2] * 2 - 1, values[1] * 2 - 1, values[0]])
            fraction = (i / count) ** 2
            rays.append(ray / np.linalg.norm(ray) * (0.1 + 0.9 * fraction))
    return np.append(np.array(rays + [np.zeros(3)] * 52), np.zeros((64, 1)), 1).astype(F32)


def to_device(depth):
    return (Z_ROW[1] / depth - Z_ROW[0]).astype(F32)


def encode_normals(normals):
    normals = normals / np.abs(normals).sum(-1, keepdims=True)
    x, y, z = np.moveaxis(normals, -1, 0)
    sign = lambda v: np.where(v >= 0, 1, -1)
    return np.stack([np.where(z >= 0, x, (1 - np.abs(y)) * sign(x)), np.where(z >= 0, y, (1 - np.abs(x)) * sign(y))], -1)


class Camera:
    """View space is x right, y up, looking down -z. rows: the inverse view matrix's, of a camera turned by yaw and pitch. turn and move: from there, in
    its view space, which the scenes are in. jitter: how far the image is moved, in pixels, y down."""

    def __init__(self, size, fov=77.6, yaw=0.7, pitch=0.3, turn=0.0, move=(0, 0, 0), jitter=(0, 0)):
        self.y = np.tan(np.radians(fov) / 2)
        self.x = self.y * size[0] / size[1]
        cy, sy, cp, sp = np.cos(yaw), np.sin(yaw), np.cos(pitch), np.sin(pitch)
        # Columns: where the view's x, y and z axes are in a world whose z is up
        right, up, back = np.array([cy, sy, 0]), np.array([sy * sp, -cy * sp, cp]), np.array([sy * cp, -cy * cp, -sp])
        ct, st = np.cos(turn), np.sin(turn)
        base = np.stack([right, up, back], 1)
        self.turn, self.move, self.jitter = np.array([[ct, 0, st], [0, 1, 0], [-st, 0, ct]]), np.array(move, float), jitter
        self.view_to_world = base @ self.turn
        self.origin = np.array([1200.0, -3400.0, 87.0]) + base @ self.move

    def rays(self, size):
        x, y = np.meshgrid((np.arange(size[0]) + 0.5 - self.jitter[0]) / size[0] * 2 - 1, 1 - (np.arange(size[1]) + 0.5 - self.jitter[1]) / size[1] * 2)
        return np.stack([x * self.x, y * self.y, -np.ones_like(x)], -1)


class Scene:
    """depth: the view's, normals: in view space, mask: where the game wants occlusion, arms: the first person arms' pixels. velocity: current - previous
    UV of what moves on its own, 1 elsewhere, None without the game's."""

    def __init__(self, camera, depth, normals, mask=None, arms=None, velocity=None):
        self.velocity = velocity
        self.camera, self.depth, self.normals = camera, depth, normals
        self.size = depth.shape[::-1]
        self.arms = np.zeros(depth.shape, bool) if arms is None else arms
        self.mask = np.ones(depth.shape, bool) if mask is None else mask
        device = np.clip(to_device(np.minimum(depth, FAR)), 0, 1)
        self.device = np.where(self.arms, device / 10, device).astype(F32)
        self.world_normals = encode_normals(normals @ camera.view_to_world.T)
        # As SmoothnessEncode packs it: 0.5 and below without occlusion
        self.smoothness = np.where(self.mask, 0.8, 0.2)


def trace(camera, size, planes=(), boxes=(), spheres=(), arms=()):
    """Planes: (normal, offset). Boxes: (center, half size, turn around y). Spheres and arms, which are spheres too: (center, radius). View space."""
    own_rays = camera.rays(size)
    rays = own_rays @ camera.turn.T
    depth, normals = np.full(rays.shape[:2], np.inf), np.zeros(rays.shape)
    normals[..., 2] = 1

    def add(distance, normal, where):
        nearer = where & (distance > 0.1) & (distance < depth)
        depth[nearer] = distance[nearer]
        normals[nearer] = np.broadcast_to(normal, rays.shape)[nearer]
        return nearer

    with np.errstate(all="ignore"):
        for normal, offset in planes:
            normal = np.array(normal, float) / np.linalg.norm(normal)
            slope = rays @ normal
            add((offset - camera.move @ normal) / slope, normal, slope < 0)
        for center, half, turn in boxes:
            c, s = np.cos(turn), np.sin(turn)
            to_box = np.array([[c, 0, s], [0, 1, 0], [-s, 0, c]])
            direction, origin = rays @ to_box.T, to_box @ (camera.move - np.array(center, float))
            low, high = (-np.array(half) - origin) / direction, (np.array(half) - origin) / direction
            near = np.minimum(low, high)
            axis = near.argmax(-1)
            distance = near.max(-1)
            face = np.eye(3)[axis] * -np.sign(np.take_along_axis(direction, axis[..., None], -1))
            add(distance, face @ to_box, distance < np.maximum(low, high).min(-1))
        is_arms = np.zeros(depth.shape, bool)
        for group in (spheres, arms):
            if group is arms:
                rays, normals = own_rays, normals @ camera.turn
            for center, radius in group:
                center = np.array(center, float) - (0 if group is arms else camera.move)
                a, b = (rays * rays).sum(-1), rays @ center
                root = b * b - a * (center @ center - radius * radius)
                distance = (b - np.sqrt(root)) / a
                nearer = add(distance, (rays * distance[..., None] - center) / radius, root > 0)
                if group is arms:
                    is_arms |= nearer
    return Scene(camera, np.where(np.isfinite(depth), depth, FAR), normals, arms=is_arms)


def get_velocity(scene, moved):
    """Scene.velocity of a camera that doesn't move. moved: (where, how far since the last frame, in view space)."""
    camera, velocity = scene.camera, np.ones((*scene.depth.shape, 2))
    get_uv = lambda points: np.stack([points[..., 0] / camera.x, -points[..., 1] / camera.y], -1) / -points[..., 2:] / 2
    points = camera.rays(scene.size) * scene.depth[..., None]
    for where, distance in moved:
        velocity[where] = (get_uv(points) - get_uv(points - np.array(distance, float)))[where]
    return velocity


ARMS = [((5, -8, -20), 3), ((7, -8.5, -17), 3.5), ((9, -7, -22), 2.5), ((8, -11, -15), 4)]


def make_scenes(size, *names, camera=None):
    """Rooms of the game's scale (the player's eyes are at 87 units), in view space. names: only those"""
    camera = camera or Camera(size)
    floor, back = ((0, 1, 0), -87), ((0, 0, 1), -420)
    walls = [((1, 0, 0), -170), ((-1, 0, 0), -190)]
    scenes = {
        "corridor": lambda: trace(camera, size, [floor, back, *walls, ((0, -1, 0), -90)]),
        "crates": lambda: trace(camera, size, [floor, back, walls[0]], [((40, -62, -260), (25, 25, 25), 0.5), ((95, -67, -230), (20, 20, 20), 0.2), ((-60, -47, -330), (40, 40, 40), 0.9), ((45, -22, -262), (15, 15, 15), 0.1)]),
        "columns": lambda: trace(camera, size, [floor, back], [((x, 0, -z), (9, 160, 9), 0.4) for x, z in ((-120, 300), (-50, 350), (30, 280), (110, 330))]),
        "stairs": lambda: trace(camera, size, [floor, ((0, 0, 1), -500)], [((0, -87 + 6 * i, -220 - 20 * i), (120, 6 * i + 0.1, 10), 0) for i in range(1, 12)]),
        "spheres": lambda: trace(camera, size, [floor, back], spheres=[((-70, -57, -240), 30), ((0, -37, -300), 50), ((60, -67, -200), 20), ((95, -72, -215), 15)]),
        # A fence of bars and wires about a pixel wide
        "fence": lambda: trace(camera, size, [floor, ((0, 0, 1), -330)], [((x, -40, -300), (0.7, 47, 0.7), 0.3) for x in range(-150, 151, 12)] + [((0, y, -298), (150, 0.5, 0.5), 0) for y in (-60, -30, 0)]),
        "arms": lambda: trace(camera, size, [floor, ((0, 0, 1), -900)], arms=ARMS),
    }
    return {name: scenes[name]() for name in names or scenes}


def find_fraction(pixels, size):
    """A float that gives them back truncated, as ResolutionScale.hpp's"""
    fraction = F32(pixels) / F32(size)
    return float(fraction if int(F32(size) * fraction) == pixels else np.nextafter(fraction, F32(1)))


class Frame:
    """A scene's inputs as the game binds them. scale: the resolution scale, with rubbish next to the scene."""

    def __init__(self, scene, full_size=None, radii=RADII):
        self.scene = scene
        self.size = scene.size
        self.full = full_size or scene.size
        self.half = (self.full[0] // 2, self.full[1] // 2)
        fraction = [find_fraction(self.size[i], self.full[i]) for i in (0, 1)]
        self.fraction = fraction
        rows = scene.camera.view_to_world
        self.high = np.array([[0, 0, 1 / self.half[0], 1 / self.half[1]], [1, VISIBLE_DISTANCE, 0, 0], radii, [1, 1, 1 / self.half[0], 1 / self.half[1]], [0] * 4], F32)
        x, y = scene.camera.x, scene.camera.y
        inverse = [[2 * x, -2 * y, -x, y], [1 / Z_ROW[1], Z_ROW[0] / Z_ROW[1], -1, 0]]
        # Of -z, as the engine's projection has it
        projection = [-0.5 / x, 0.5 / y, 0, 0]
        view = [[*row, origin] for row, origin in zip(rows, scene.camera.origin)]
        self.low = np.array([[0, 0, *Z_ROW], *view, [*fraction, 1 / fraction[0], 1 / fraction[1]], *inverse, [0] * 4, projection], F32)

    def place(self, texels, rubbish):
        """In the top left of the full size target"""
        texels = np.asarray(texels, F32)
        full = np.full((self.full[1], self.full[0], *texels.shape[2:]), rubbish, F32)
        full[:self.size[1], :self.size[0]] = texels
        return full

    def add_to(self, job):
        """The images: device depth, normals, specular and smoothness"""
        spec = np.zeros((*self.scene.depth.shape, 4), F32)
        spec[..., 3] = self.scene.smoothness
        # Next to the scene: a wall right in front of the camera
        self.depth = job.image(R32F, self.place(self.scene.device, 0.5))
        self.normals = job.image(RG16F, self.place(self.scene.world_normals, 0.3))
        self.spec = job.image(RGBA8, self.place(spec, 0.9))
        velocity = self.scene.velocity
        self.velocity = None if velocity is None else job.image(RG16F, self.place(np.where(velocity < 1, velocity * self.fraction, 1), 1.0))
        self.levels = [job.image(R16F, level) for level in self.downsampled()]

    def downsampled(self):
        """The game's 0x19810FC0, twice: 1 - the farthest device depth, the arms' scaled back"""
        depth = self.place(self.scene.device, 1.0)
        levels = []
        for _ in range(2):
            h, w = depth.shape[0] // 2, depth.shape[1] // 2
            depth = depth[:h * 2, :w * 2].reshape(h, 2, w, 2).max((1, 3))
            levels.append(1 - np.where(depth < Z_ROW[1] / 3.5 - Z_ROW[0], depth * 10, depth))
        return levels


def run_game(job, frame, shader, frame_number=0):
    """The game's SSDO compute shader. Returns its R8 target."""
    half, quarter = frame.levels
    target = job.image(R8, size=frame.half)
    high = frame.high.copy()
    high[4] = frame_number
    job.mark()
    groups = [int(np.ceil(frame.half[i] * frame.fraction[i]) + 7) // 8 for i in (0, 1)]
    job.run((shader, "main"), groups, {0: ("U", job.buffer(high.tobytes())), 1: ("U", job.buffer(frame.low.tobytes())), 2: ("U", job.buffer(get_kernel().tobytes())),
                                       3: ("P", frame.depth), 4: ("P", frame.normals), 5: ("P", frame.spec), 6: ("C", quarter), 7: ("C", half), 8: ("I", target)})
    job.mark()
    return target


class Module:
    """Core's images: its history's, of an even and an odd noise index, and those of one frame"""

    def __init__(self, job, size, lut):
        self.history = [job.image(RG16U, size=size) for _ in range(2)]
        self.none = job.image(RG16U, np.zeros((size[1], size[0], 2), F32))
        self.no_velocity = job.image(RG16F, np.ones((1, 1, 2), F32))
        self.pyramid, self.occlusion, self.lut = job.image(R32F, size=size, mips=5), [job.image(RG8, size=size) for _ in range(2)], job.image(R16U, lut)


def run_core(job, shaders, inputs, gtvbao, images, module, has_history=True, mark=lambda: None):
    """VulkanXeGTAO.cpp's passes, from depth, normals and motion to visibility"""
    size = inputs.size
    groups = lambda x, y=8: ((size[0] + x - 1) // x, (size[1] + y - 1) // y)
    constants = job.buffer(inputs.core)
    current, other = module.occlusion
    job.luma((shaders["prefilter_depths16x16_cs"], "prefilter_depths16x16_cs"), groups(16, 16), constants, [images["depth"]], [(module.pyramid, mip) for mip in range(5)])
    mark()
    main = "gtvbao_main_pass_cs" if gtvbao else "main_pass_cs"
    job.luma((shaders[main], main), groups(8), constants, [module.pyramid, images["normals"], module.lut], [(current,)])
    mark()
    if has_history:
        this, last = module.history[inputs.noise % 2], module.none if inputs.reset else module.history[(inputs.noise + 1) % 2]
        job.luma((shaders["temporal_pass_cs"], "temporal_pass_cs"), groups(8), constants, [current, last, images["motion"], images["depth"]], [(other,), (this,)])
        current, other = other, current
        mark()
    for _ in range(1, inputs.passes):
        job.luma((shaders["denoise"], "denoise_pass_cs"), groups(16), constants, [current], [(other,)])
        current, other = other, current
    job.luma((shaders["final"], "denoise_pass_cs"), groups(16), constants, [current], [(images["visibility"],)])
    mark()


def make_images(job, frame, size):
    """The mod's. size: half the scene's"""
    return {"depth": job.image(R32F, size=size), "normals": job.image(RG8_SNORM4, size=size), "motion": job.image(RG16F, size=size), "visibility": job.image(R16F, size=size),
            "result": job.image(R16F, size=frame.full), "half": job.image(R8, size=frame.half)}


def run_luma(job, frame, shaders, inputs, gtvbao, images, module, marks=False):
    """Luma's passes in the order of Main.cpp. shaders: compile_shaders' result, inputs: Inputs, images: make_images'."""
    size = inputs.size
    get_groups = lambda area: [(side + 7) // 8 for side in area]
    own = job.buffer(inputs.constants)
    velocity = module.no_velocity if frame.velocity is None else frame.velocity
    mark = job.mark if marks else lambda: None
    mark()
    job.luma((shaders["inputs_cs"], "inputs_cs"), get_groups(size), own, [frame.depth, frame.normals, velocity], [(images["depth"],), (images["normals"],), (images["motion"],)])
    mark()
    run_core(job, shaders, inputs, gtvbao, images, module, mark=mark)
    job.luma((shaders["apply_cs"], "apply_cs"), get_groups(frame.size), own, [images["visibility"], images["depth"], frame.depth, frame.normals, frame.spec], [(images["result"],)])
    mark()
    job.luma((shaders["half_cs"], "half_cs"), get_groups(frame.half), own, [images["result"]], [(images["half"],)])
    mark()


def compile_shaders(output, development=0, mutated=None):
    """{entry or name: SPIR-V's path without ".spv"}, as Core compiles its own shaders for Vulkan. Asserts that there are no warnings. mutated: a folder
    whose files come before the repository's."""
    dxc = os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe")
    folders = [folder for folder in (mutated, GAME, CORE) if folder]
    own, core = (next(filter(os.path.exists, (os.path.join(folder, name) for folder in folders))) for name in ("Luma_DOOM_AO.hlsl", os.path.join("Core", "Luma_XeGTAO.hlsl")))
    normals = ["INPUT_NORMALS=1"]
    sources = {entry: (own, entry, []) for entry in ("inputs_cs", "apply_cs", "half_cs", "half_ps")}
    sources |= {entry: (core, entry, normals) for entry in ("prefilter_depths16x16_cs", "main_pass_cs", "gtvbao_main_pass_cs")}
    sources["temporal_pass_cs"] = (core, "temporal_pass_cs", ["XE_GTAO_TEMPORAL=1"])
    sources |= {"denoise": (core, "denoise_pass_cs", []), "final": (core, "denoise_pass_cs", ["XE_GTAO_FINAL_APPLY=1"])}
    jobs = {}
    for name, (source, entry, defines) in sources.items():
        path = os.path.join(output, f"{name}{development}")
        stage = "ps" if entry.endswith("_ps") else "cs"
        command = [dxc, "-T", stage + "_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", *(part for folder in folders for part in ("-I", folder)), source, "-Fo", path + ".spv",
                   "-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", str(SAMPLER), "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"]
        for define in ["_VULKAN=1", f"DEVELOPMENT={development}", *defines] + [f"LUMA_{cbuffer}_CB_INDEX=b{slot}, space7" for cbuffer, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11))]:
            command += ["-D", define]
        jobs[name] = (path, subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True))
    for name, (path, job) in jobs.items():
        messages = job.communicate()[0]
        assert job.returncode == 0 and "warning" not in messages, f"{name}: {messages}"
    return {name: path for name, (path, _) in jobs.items()}


class Inputs:
    """What AmbientOcclusion.hpp and Core's XeGTAO make of one of a row of frames (AoCheck.cpp)"""

    def __init__(self, size, passes, noise, reset, constants, core, lut):
        self.size, self.passes, self.noise, self.reset, self.constants, self.core, self.lut = size, passes, noise, reset, constants, core, lut


def make_inputs(check, folder, frames, method, quality=-1, full=False):
    """Of each of the frames, one after the other. method: 1 XeGTAO, 2 GT-VBAO. quality: -1 for the mod's. full: at the scene's size, not at half of it."""
    source, target = os.path.join(folder, "constants"), os.path.join(folder, "inputs")
    with open(source, "wb") as file:
        for frame in frames:
            file.write(frame.high.tobytes() + frame.low[:7].tobytes() + np.array([frame.velocity is not None, 0, 0, 0], np.uint32).tobytes())
    ran = subprocess.run([check, source, *map(str, (*frames[0].full, method, quality, int(full))), target], capture_output=True, text=True)
    assert ran.returncode == 0, ran.stdout
    with open(target, "rb") as file:
        data = file.read()
    lut, stride = np.frombuffer(data[-8192:], np.uint16).reshape(64, 64), 112 + 160
    inputs = []
    for i, line in enumerate(ran.stdout.splitlines()):
        width, height, passes, noise, reset = map(int, line.split())
        assert (width, height) == tuple(side if full else (side + 1) // 2 for side in frames[i].size), "the scene's size"
        inputs.append(Inputs((width, height), passes, noise, reset, data[i * stride:i * stride + 112], data[i * stride + 112:(i + 1) * stride], lut))
    return inputs
