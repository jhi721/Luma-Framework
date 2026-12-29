"""XeGTAO and GT-VBAO on a GPU without a game: how far off, how restless, how slow to follow and how expensive a setting is.

    python Check.py [names of settings] [--gpu nvidia | amd] [--bistro] [--cost | --truth] [--images <folder>]

Scenes.py's scenes are traced on the GPU (AoCheck.hlsl) and go through Core's shaders as a game would run them. Without names: the settings that ship.
All numbers are percent of visibility:
  bias     mean difference from the converged occlusion of the same method and steps at the full size; dark: in the darkest tenth of it, near: in
           the pixels where the reference changes over a few pixels (contacts)
  error    rms of the difference that stays over the frames
  flicker  rms of its change from frame to frame, still camera, jitter on; slow: of the means over the 8 frames of a jitter period, which an
           upscaler can't average out; thin: slow, with a fence and grass a pixel wide; p99: slow, of the worst hundredth
  trail    how much of the occlusion from 16 frames before is left where something passed (positive: a ghost)
  fresh    rms where something was 2 frames before
  mover    rms on what moves
  walk     rms with a moving camera
The steps change the strength itself, which no averaging brings back. --truth has that: the converged occlusion of a method's steps against traced
rays, with the power that fits best.
--bistro: a street and a cafe (Bistro.py) in place of Scenes.py's.
The references are made on NVIDIA and kept in %TEMP%\\LumaAoCheck. The GPU runs go through GpuLock.py. VULKAN_SDK: for dxc and the loader. Needs Visual Studio."""
import argparse
import concurrent.futures
import dataclasses
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
for folder in ("DoomToneCheck", "DoomAoCheck"):
    sys.path.insert(0, os.path.join(HERE, "..", folder))
import Ao  # noqa: E402
import Bistro  # noqa: E402
import Native  # noqa: E402
import Scenes  # noqa: E402

F32 = np.float32
SIZE = (1280, 720)
WARM, MEASURED = 32, 32
R32F, R16F, RG16F, RG8, RG8_SNORM4, R16U = Ao.R32F, Ao.R16F, Ao.RG16F, Ao.RG8, Ao.RG8_SNORM4, Ao.R16U
RG16U = Ao.RG16U
POWER = 1.5  # Params' default


@dataclasses.dataclass(frozen=True)
class Setting:
    vbao: bool
    slices: int
    steps: int
    half: bool = False
    weight: float = 0.94  # 0: no history, a noise that stays
    denoise: int = 1  # Passes, 0: none
    pick: int = 1  # AoCheck.hlsl's PICK
    first: int = 0  # Of the filter's passes, those before the history
    defines: tuple = ()
    thickness: float = 0.2  # GT-VBAO's, of the radius
    beta: float = 1.2  # The filter's weight of the pixel itself
    motion: int = 1  # 0: as if the game had no motion vectors
    camera: int = 1  # 0: as if the camera never moved. Both are to see that the numbers notice.


CACHE = os.path.join(tempfile.gettempdir(), "LumaAoCheck")
SHIPPED = ("xe-6x3-half", "vb-4x8-half", "xe-7x3-half-still", "vb-6x8-half-still")  # XeGTAOModule.hpp's medium quality


def read_setting(name):
    """From e.g. "xe-2x3-half", "vb-1x8-half-weight=0.95-thickness=0.2" or, without a history, "xe-13x3-full-still\""""
    found = re.fullmatch(r"(xe|vb)-(\d+)x(\d+)-(full|half)(-still)?((?:-\w+=[\w.,]+)*)", name)
    if not found:
        raise SystemExit(f"not a setting: {name}")
    method, slices, steps, size, still, rest = found.groups()
    changes = {"weight": 0.0, "denoise": 2} if still else {}
    for change in filter(None, rest.split("-")):
        key, value = change.split("=")
        if key == "count" and value == "0":  # The history without a count
            changes["defines"] = ("XE_GTAO_TEMPORAL_COUNT=0",)
        elif key == "count":  # Another window, deviations and distrust than the shader's: count=2,1.0,0.5
            window, deviations, distrust = value.split(",")
            changes["defines"] = f"XE_GTAO_TEMPORAL_WINDOW={window}", f"XE_GTAO_TEMPORAL_DEVIATIONS={deviations}", f"XE_GTAO_TEMPORAL_DISTRUST={distrust}"
        else:
            changes[key] = (float if key in ("weight", "thickness", "beta") else int)(value)
    return Setting(method == "vb", int(slices), int(steps), size == "half", **changes)


THICKNESSES = (0.1, 0.2, 0.35, 0.5)


def get_reference(setting):
    """Many slices, without a filter"""
    return Setting(setting.vbao, 32, setting.steps, weight=0, denoise=0, thickness=setting.thickness)


def make_lut():
    """As XeGTAOModule.hpp's HilbertLut"""
    y, x = np.mgrid[:64, :64]
    index = np.zeros((64, 64), int)
    level = 32
    while level:
        rx, ry = (x & level) != 0, (y & level) != 0
        index += level * level * ((3 * rx) ^ ry)
        flipped = ~ry & rx
        x, y = np.where(flipped, 63 - x, x), np.where(flipped, 63 - y, y)
        x, y = np.where(ry, x, y), np.where(ry, y, x)
        level //= 2
    return index


class Bench:
    def __init__(self, folder):
        self.folder, self.shaders, self.lock, self.runs = folder, {}, threading.Lock(), 0
        self.dxc = os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe")
        built, printed = Native.run(folder, [os.path.join(HERE, "..", "DoomAoCheck", "GpuRun.cpp")])
        assert built is not None, printed
        self.program = os.path.join(folder, "GpuRun.exe")

    def compile(self, source, entry, *defines):
        """(SPIR-V's path without ".spv", entry), compiled as Core does for Vulkan"""
        key = source, entry, defines
        with self.lock:
            if key in self.shaders:
                return self.shaders[key]
            path = os.path.join(self.folder, f"shader{len(self.shaders)}")
            file = os.path.join(HERE, "AoCheck.hlsl") if source == "own" else os.path.join(Ao.CORE, "Core", "Luma_XeGTAO.hlsl")
            command = [self.dxc, "-T", "cs_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-I", Ao.CORE, file, "-Fo", path + ".spv", "-fvk-b-shift", str(Ao.CBUFFER), "0",
                       "-fvk-s-shift", str(Ao.SAMPLER), "all", "-fvk-u-shift", str(Ao.UAV), "all", "-fspv-use-unknown-image-format"]
            for define in ("_VULKAN=1", "DEVELOPMENT=0", *defines):
                command += ["-D", define]
            ran = subprocess.run(command, capture_output=True, text=True)
            assert ran.returncode == 0 and "warning" not in ran.stderr, f"{entry}: {ran.stderr}"
            self.shaders[key] = path, entry
            return self.shaders[key]

    def make_folder(self):
        with self.lock:
            self.runs += 1
            folder = os.path.join(self.folder, f"run{self.runs}")
        os.mkdir(folder)
        return folder


class Run:
    """One job: a row of frames of one size"""

    def __init__(self, bench, size):
        self.bench, self.size, self.job = bench, size, Ao.Job(bench.make_folder())
        self.scenes = {}
        self.lut = self.job.image(R16U, make_lut())

    def groups(self, size, x=8, y=8):
        return (size[0] + x - 1) // x, (size[1] + y - 1) // y

    def trace(self, frame):
        """Depth, normals, motion and the objects' indices"""
        if frame.key not in self.scenes and hasattr(frame, "load"):
            depth, normals, there = frame.load()
            still = np.full((*depth.shape, 2), 65504, F32)
            self.scenes[frame.key] = [self.job.image(form, texels) for form, texels in ((R32F, depth), (RG8_SNORM4, normals), (RG16F, still), (R16F, there))]
        if frame.key not in self.scenes:
            images = [self.job.image(form, size=self.size) for form in (R32F, RG8_SNORM4, RG16F, R16F)]
            self.job.luma(self.bench.compile("own", "scene_cs", "SCENE=1"), self.groups(self.size), self.job.buffer(frame.get_constants()), [], [(image,) for image in images])
            self.scenes[frame.key] = images
        return self.scenes[frame.key]

    def truth(self, frame, passes=32):
        last, this = (self.job.image(R32F, size=self.size) for _ in range(2))
        for i in range(passes):
            self.job.luma(self.bench.compile("own", "truth_cs", "SCENE=1"), self.groups(self.size), self.job.buffer(frame.get_constants(i)), [last], [(this,)])
            last, this = this, last
        return last

    def constants(self, setting, frame, size, noise):
        camera, previous = frame.camera, frame.previous
        floats = [1 / size[0], 1 / size[1], *camera.mul, *camera.add, 0.1, 1000, 0.5, 1.457, 0.615, POWER, setting.beta, 2, 0]
        tail = [setting.slices, setting.thickness, 0, 0, 0, 0, *camera.to_previous(previous if setting.camera else camera).ravel(), *previous.mul, setting.weight]
        return self.job.buffer(np.array(floats, F32).tobytes() + np.array([noise, 1, 0], np.uint32).tobytes() + np.array(tail, F32).tobytes() + np.array([setting.motion], np.uint32).tobytes() + np.array([1, 1, 0, 0], F32).tobytes())

    def occlusion(self, setting, frames, marked=None, noise=0):
        """The visibility of each frame, at the full size. marked: the frame with a mark after each pass, one before. noise: its index without a history."""
        job, compile_shader = self.job, self.bench.compile
        size = tuple(side // 2 for side in self.size) if setting.half else self.size
        steps = f"GTVBAO_STEP_COUNT={setting.steps}.0" if setting.vbao else f"STEPS_PER_SLICE={setting.steps}.0"
        defines = (steps, *setting.defines)
        pyramid = job.image(R32F, size=size, mips=5)
        occlusion = [job.image(RG8, size=size) for _ in range(2)]
        kind = RG16F if "XE_GTAO_TEMPORAL_COUNT=0" in setting.defines else RG16U
        history = [job.image(kind, size=size) for _ in range(2)]
        none = job.image(kind, np.zeros((size[1], size[0], 2), F32))
        if setting.half:
            half_images = [job.image(form, size=size) for form in (R32F, RG8_SNORM4, RG16F, R16F)]
        results = []
        for i, frame in enumerate(frames):
            sources = self.trace(frame)
            result = job.image(R16F, size=self.size)
            mark = job.mark if frame is marked else lambda: None
            mark()
            depth, normals, motion, visibility = *sources[:3], result
            if setting.half:
                camera = frame.camera
                own = job.buffer(np.array([*camera.mul, *camera.add], F32).tobytes() + np.array([*self.size, i, 0], np.uint32).tobytes())
                job.luma(compile_shader("own", "inputs_cs", f"PICK={setting.pick}"), self.groups(size), own, sources[:3], [(image,) for image in half_images[:3]])
                depth, normals, motion, visibility = half_images
                mark()
            constants = self.constants(setting, frame, size, i if setting.weight else noise)
            job.luma(compile_shader("core", "prefilter_depths16x16_cs", "INPUT_NORMALS=1", *defines), self.groups(size, 16, 16), constants, [depth], [(pyramid, mip) for mip in range(5)])
            mark()
            job.luma(compile_shader("core", "gtvbao_main_pass_cs" if setting.vbao else "main_pass_cs", "INPUT_NORMALS=1", *defines), self.groups(size), constants, [pyramid, normals, self.lut], [(occlusion[0],)])
            mark()
            current, other = occlusion
            for _ in range(setting.first):
                job.luma(compile_shader("core", "denoise_pass_cs", *setting.defines), self.groups(size, 16), constants, [current], [(other,)])
                current, other = other, current
            if setting.weight:
                job.luma(compile_shader("core", "temporal_pass_cs", "XE_GTAO_TEMPORAL=1", *setting.defines), self.groups(size), constants, [current, history[(i + 1) % 2] if i else none, motion, depth], [(other,), (history[i % 2],)])
                current, other = other, current
                mark()
            for _ in range(1 + setting.first, setting.denoise):
                job.luma(compile_shader("core", "denoise_pass_cs", *setting.defines), self.groups(size, 16), constants, [current], [(other,)])
                current, other = other, current
            if setting.denoise:
                job.luma(compile_shader("core", "denoise_pass_cs", "XE_GTAO_FINAL_APPLY=1", *setting.defines), self.groups(size, 16), constants, [current], [(visibility,)])
            else:
                job.luma(compile_shader("core", "resolve_cs"), self.groups(size), constants, [current], [(visibility,)])
            mark()
            if setting.half:
                job.luma(compile_shader("own", "upsample_cs"), self.groups(self.size), own, [sources[0], sources[1], visibility, depth], [(result,)])
                mark()
            results.append(result)
        return results

    def execute(self, images, gpu, repeats=1):
        for image in set(images):
            self.job.read(image)
        found, times = self.job.execute(self.bench.program, gpu, repeats)
        shutil.rmtree(self.job.folder)
        return [found[image] for image in images], times


class References:
    """The converged occlusion of frames, and their objects' indices, made once"""

    def __init__(self, bench):
        self.bench = bench
        os.makedirs(CACHE, exist_ok=True)
        effects = os.path.join(Ao.CORE, "Includes", "Effects")
        paths = [os.path.join(HERE, name) for name in ("AoCheck.hlsl", "Scenes.py", "Bistro.py")] + [os.path.join(effects, name) for name in ("XeGTAO.hlsl", "GTVBAO.hlsl", "XeGTAO_ViewCenteredSlices.hlsl")]
        digest = hashlib.sha1()
        for path in paths:
            with open(path, "rb") as file:
                digest.update(file.read())
        self.sources = digest.hexdigest()

    def get(self, setting, name, frames):
        setting = get_reference(setting)
        paths = [os.path.join(CACHE, hashlib.sha1(f"{self.sources} {setting} {name} {frame.key} {SIZE}".encode()).hexdigest()[:20] + ".npy") for frame in frames]
        missing = {path: frame for path, frame in zip(paths, frames) if not os.path.exists(path)}
        if missing:
            run = Run(self.bench, SIZE)
            images = []
            for frame in missing.values():
                # Four noises, for what 8 bits lose
                images += [run.occlusion(setting, [frame], noise=noise * 7)[0] for noise in range(4)] + [run.trace(frame)[3]]
            found, _ = run.execute(images, "nvidia")
            for i, path in enumerate(missing):
                # Renamed when it's whole: other processes read them
                part = f"{path}.{os.getpid()}.{threading.get_ident()}.npy"
                np.save(part, np.stack([np.mean(found[i * 5:i * 5 + 4], 0), found[i * 5 + 4]]).astype(np.float16))
                os.replace(part, path)
        return [tuple(np.load(path).astype(F32)) for path in paths]


def rms(values):
    return float(np.sqrt(np.mean(np.square(values, dtype=np.float64))))


def near_contacts(reference):
    """Where it changes by more than 5% over 4 pixels"""
    change = np.zeros(reference.shape, F32)
    for axis in (0, 1):
        change = np.maximum(change, np.abs(np.roll(reference, 2, axis) - np.roll(reference, -2, axis)))
    return change > 0.05


def measure_still(bench, references, setting, gpu, name, images, world):
    frames = world.make_still(name, SIZE, WARM + MEASURED)
    run = Run(bench, SIZE)
    found, _ = run.execute(run.occlusion(setting, frames)[WARM:], gpu)
    reference = references.get(setting, name, frames[:Scenes.JITTERS])
    solid = np.all([index >= 0 for _, index in reference], 0)
    truth = np.stack([visibility for visibility, _ in reference])
    error = np.stack(found) - np.concatenate([truth] * (MEASURED // Scenes.JITTERS))
    still, slow = error.mean(0), error.reshape(-1, Scenes.JITTERS, *truth.shape[1:]).mean(1).std(0)
    average = truth.mean(0)
    dark = (average <= np.quantile(average[solid], 0.1)) & solid
    if images:
        save(os.path.join(images, f"{name}.png"), np.concatenate([found[-1], truth[-1]], 1))
    return {"bias": still[solid].mean(), "dark": still[dark].mean(), "near": still[near_contacts(average) & solid].mean(), "error": rms(still[solid]), "flicker": rms(error.std(0)[solid]), "slow": rms(slow[solid]),
            "p99": np.quantile(slow[solid], 0.99)}


def measure_movers(bench, references, setting, gpu, images):
    frames = Scenes.make_movers(SIZE, WARM + MEASURED)
    run = Run(bench, SIZE)
    found, _ = run.execute(run.occlusion(setting, frames)[-16:], gpu)
    reference = references.get(setting, "movers", frames[-32:])
    is_mover = lambda indices: indices >= len(Scenes.MOVERS) - 2
    trails, fresh, own = [], [], []
    for i, image in enumerate(found):
        (now, index), (before, _) = reference[16 + i], reference[i]
        own.append(rms((image - now)[is_mover(index)]))
        still = ~is_mover(index) & (index >= 0)
        passed = still & (np.abs(before - now) > 0.05)
        trails.append(((image - now) * np.sign(before - now))[passed].mean())
        fresh.append(rms((image - now)[still & is_mover(reference[14 + i][1])]))
    if images:
        save(os.path.join(images, "movers.png"), np.concatenate([image, now], 1))
    return {"trail": np.mean(trails), "fresh": np.mean(fresh), "mover": np.mean(own)}


def measure_walk(bench, references, setting, gpu, name, world):
    frames = Bistro.make_walk(name, SIZE, 40) if world is Bistro else Scenes.make_walk(SIZE, WARM + MEASURED)
    run = Run(bench, SIZE)
    found, _ = run.execute(run.occlusion(setting, frames)[-16:], gpu)
    return float(np.mean([rms((image - now)[index >= 0]) for image, (now, index) in zip(found, references.get(setting, name + "walk", frames[-16:]))]))


def measure(bench, references, setting, gpu, images=None, world=Scenes):
    names = Bistro.VIEWS if world is Bistro else Scenes.SCENES
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        walks = [pool.submit(measure_walk, bench, references, setting, gpu, name, world) for name in (Bistro.WALKS if world is Bistro else ("",))]
        movers = None if world is Bistro else pool.submit(measure_movers, bench, references, setting, gpu, images)
        rows = {name: pool.submit(measure_still, bench, references, setting, gpu, name, images, world) for name in names}
        rows = {name: row.result() for name, row in rows.items()}
        result = {key: np.mean([row[key] for row in rows.values()]) for key in next(iter(rows.values()))}
        result["thin"] = np.mean([rows[name]["slow"] for name in world.THIN])
        if movers:
            result |= movers.result()
        result["walk"] = np.mean([walk.result() for walk in walks])
    return {key: 100 * float(value) for key, value in result.items()}


def compare_truth(bench, world):
    """Of each method's steps and thickness: the power that fits traced rays best, and what is left"""
    steps = {False: (2, 3, 4, 6, 8, 12, 16), True: (6, 8, 12, 16, 24)}
    settings = [Setting(False, 32, count) for count in steps[False]] + [Setting(True, 32, count, thickness=thickness) for thickness in THICKNESSES for count in steps[True]]
    found = {}
    for name in Bistro.VIEWS if world is Bistro else Scenes.SCENES:
        run = Run(bench, SIZE)
        frame, = world.make_still(name, SIZE, 1, False)
        images = [run.occlusion(get_reference(setting), [frame])[0] for setting in settings]
        truth = run.job.image(R32F, frame.load_truth()) if world is Bistro else run.truth(frame)
        found[name], _ = run.execute([*images, truth, run.trace(frame)[3]], "nvidia")
    print(" " * 20 + f"{'power':>9}{'rms':>9}{'bias':>9}   rms by scene: " + ", ".join(found))
    for i, setting in enumerate(settings):
        fits = []
        for power in np.arange(0.4, 4.01, 0.1):
            errors = [(images[i] ** (power / POWER) - images[-2])[images[-1] >= 0] for images in found.values()]
            fits.append((float(np.mean([rms(error) for error in errors])), power, errors))
        left, power, errors = min(fits, key=lambda fit: fit[0])
        name = f"vb {setting.steps} steps, {setting.thickness}" if setting.vbao else f"xe {setting.steps} steps"
        print(f"{name:20}{power:9.1f}{100 * left:9.2f}{100 * np.mean([error.mean() for error in errors]):9.2f}   " + " ".join(f"{100 * rms(error):6.2f}" for error in errors))


def measure_cost(bench, setting, gpu, size):
    """Microseconds of each pass"""
    run = Run(bench, size)
    frames = Scenes.make_still("crates", size, 2)
    run.occlusion(setting, frames, frames[1])
    return run.execute([], gpu, 200 if gpu == "nvidia" else 15)[1]


def save(path, image):
    """An 8 bit gray PNG"""
    import struct
    import zlib
    rows = np.rint(np.clip(image, 0, 1) * 255).astype(np.uint8)
    chunk = lambda kind, data: struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    with open(path, "wb") as file:
        file.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", rows.shape[1], rows.shape[0], 8, 0, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(np.pad(rows, ((0, 0), (1, 0))).tobytes(), 3)) + chunk(b"IEND", b""))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("names", nargs="*", metavar="setting", help="xe or vb, slices x steps, full or half, e.g. " + ", ".join(SHIPPED))
    parser.add_argument("--gpu", choices=("nvidia", "amd"), default="nvidia")
    parser.add_argument("--bistro", action="store_true", help="Bistro in place of the simple scenes")
    parser.add_argument("--cost", action="store_true", help="only the GPU time")
    parser.add_argument("--truth", action="store_true", help="only the methods' steps against traced rays")
    parser.add_argument("--images", help="a folder for images: a setting's next to the reference")
    arguments = parser.parse_args()
    started = time.perf_counter()
    world = Bistro if arguments.bistro else Scenes
    with tempfile.TemporaryDirectory() as folder:
        bench = Bench(folder)
        if arguments.truth:
            compare_truth(bench, world)
        references = References(bench)
        for i, name in enumerate(() if arguments.truth else arguments.names or SHIPPED):
            setting = read_setting(name)
            if arguments.cost:
                spans = [measure_cost(bench, setting, arguments.gpu, size) for size in (((1920, 1080), (2560, 1440), (3840, 2160)) if arguments.gpu == "nvidia" else (SIZE,))]
                print(f"{name:32}" + "   ".join(f"{sum(times) / 1000:6.2f} ms" for times in spans) + f"   the last by pass (us): {spans[-1]}", flush=True)
                continue
            images = arguments.images and os.path.join(arguments.images, name)
            if images:
                os.makedirs(images, exist_ok=True)
            result = measure(bench, references, setting, arguments.gpu, images, world)
            if i == 0:
                print(" " * 32 + "".join(f"{key:>9}" for key in result))
            print(f"{name:32}" + "".join(f"{value:9.2f}" for value in result.values()), flush=True)
    print(f"{time.perf_counter() - started:.0f} s")


if __name__ == "__main__":
    main()
