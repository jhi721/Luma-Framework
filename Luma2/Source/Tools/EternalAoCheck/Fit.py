"""How strong Luma's ambient occlusion is next to DOOM Eternal's own, by distance and by the game's quality.

    python Fit.py <folder with the game's SPIR-V, <hash>.<stage>.spv> [--search [low | medium | high]] [--bistro | --rooms] [--size 1920 1080] [--method XeGTAO | GTVBAO] [--tuning radius falloff power gun] [--sixteen]

Simple rooms and crates at 2 to 16 m (Eternal.py) and four views of Amazon Lumberyard Bistro (AoCheck's Bistro.py), at a field of view of 90 and 120.
Each number is of what the game's shaders multiply their light with. Without --tuning: AmbientOcclusion.hpp's, and for
GT-VBAO the second number is the thickness. --search: many radii, falloffs or thicknesses, and powers
against that quality of the game's, the medium one without a name. --sixteen: the game's
occlusion in images of 16 bits, as the mod makes them, and not in its own of 8. On NVIDIA. VULKAN_SDK: for dxc and the loader. Needs Visual Studio."""
import argparse
import concurrent.futures
import itertools
import os
import re
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
for folder in ("DoomToneCheck", "AoCheck"):
    sys.path.insert(0, os.path.join(HERE, "..", folder))
import Bistro  # noqa: E402
import Eternal  # noqa: E402
import Native  # noqa: E402
from Eternal import Ao, Tuning  # noqa: E402

ROOMS = ("corridor", "columns", "stairs", "spheres", "fence", "gun", "crates 2", "crates 3", "crates 4", "crates 6", "crates 8", "crates 16")
DISTANCES = ((1.5, 3), (3, 6), (6, 12), (12, 24))
FOVS = (90, 120)
BLOCK = 12  # Pixels to a side that are compared as one
F32 = np.float32


def read_tuning(method):
    """The method's radius, falloff or thickness, power and gun's radius"""
    with open(Eternal.HEADER, encoding="utf-8") as file:
        code = file.read()
    values = {name: float(re.search(rf"{method.upper()}_TUNING = {{[^}}]*\.{name} = ([\d.]+)f", code).group(1)) for name in ("radius", "gun_radius", "power", *(["thickness"] if method == "GTVBAO" else []))}
    return values["radius"], values.get("thickness") or float(re.search(r"AO_FALLOFF = ([\d.]+)f", code).group(1)), values["power"], values["gun_radius"]


def load_views(size):
    """Bistro as a scene of the game's, {name: scene}"""
    frames = {}
    for name, fov in itertools.product(Bistro.VIEWS, FOVS):
        model, origin, yaw, pitch = Bistro.VIEWS[name]
        camera = Bistro.Scenes.Camera(size, origin, np.radians(yaw), np.radians(pitch), fov=Eternal.get_vertical_fov(fov))
        frames[name, fov] = Bistro.Frame(model, camera, camera, 0, -1)
    Bistro.prepare(list(frames.values()))
    scenes = {}
    for (name, fov), frame in frames.items():
        depth, normals, there = frame.load()
        normals = normals[..., :3] / np.maximum(np.linalg.norm(normals[..., :3], axis=-1, keepdims=True), 1e-6)
        scenes[name, fov] = Eternal.Scene(Eternal.make_camera(size, fov), np.where(there > 0, depth, np.inf), normals * [1, 1, -1])
    return scenes


class Bench:
    def __init__(self, folder, output, sixteen=False, method="XeGTAO"):
        self.output, self.sixteen, self.method, self.runs = output, sixteen, method, 0
        with concurrent.futures.ThreadPoolExecutor() as pool:
            programs = [pool.submit(Native.run, output, [source], game="DOOM Eternal") for source in (os.path.join(HERE, "EternalAoCheck.cpp"), os.path.join(HERE, "..", "DoomAoCheck", "GpuRun.cpp"))]
            self.shaders = Eternal.compile_shaders(output)
            for program in programs:
                built, printed = program.result()
                assert built is not None, printed
        self.game = Eternal.prepare_game(folder, output)
        self.own = read_tuning(method)

    def run(self, scenes, tunings, qualities):
        """scenes: {name: scene}. tunings: (radius, falloff or thickness, power, gun radius). Returns {name: {quality or tuning: image}}"""
        folder = os.path.join(self.output, f"run{self.runs}")
        self.runs += 1
        os.mkdir(folder)
        job, images = Ao.Job(folder), {}
        for name, scene in scenes.items():
            frame = Eternal.Frame(scene)
            frame.add_to(job)
            Eternal.run_downsample(job, frame, self.game[Eternal.DOWNSAMPLE])
            found = images[name] = {quality: Eternal.run_consumer(job, self.shaders, Eternal.run_game(job, frame, self.game, quality, copy_shader=self.shaders["copy_cs"] if self.sixteen else None), frame.normals, frame.size) for quality in qualities}
            luma = None
            for tuning in tunings:
                radius, second, power, gun = tuning
                shape = {"thickness": second / self.own[1]} if self.method == "GTVBAO" else {"falloff": second}
                inputs = Eternal.make_inputs(os.path.join(self.output, "EternalAoCheck.exe"), folder, [frame] * 24, Tuning(radius / self.own[0], gun / self.own[3], power / self.own[2], **shape), self.method)
                luma = luma or Eternal.Luma(job, self.shaders, frame.half, inputs[0].lut, method=self.method)
                results = [luma.run(frame, item, i == 0) for i, item in enumerate(inputs)]
                found[tuning] = Eternal.run_consumer(job, self.shaders, results[-8:], frame.normals, frame.size)
        for image in (image for found in images.values() for image in found.values()):
            job.read(image)
        texels, _ = job.execute(os.path.join(self.output, "GpuRun.exe"), "nvidia")
        for entry in os.scandir(folder):
            os.remove(entry.path)
        return {name: {key: texels[image] for key, image in found.items()} for name, found in images.items()}


def to_blocks(image):
    height, width = (side // BLOCK * BLOCK for side in image.shape)
    return image[:height, :width].reshape(height // BLOCK, BLOCK, width // BLOCK, BLOCK).mean((1, 3))


def compare(ours, game, where):
    """Our share of the game's darkening, rms in blocks, and the two means"""
    weight = to_blocks(where.astype(F32))
    solid = weight > 0.99
    own, other = (1 - to_blocks(np.where(where, image, 1)) for image in (ours, game))
    if solid.sum() < 20:
        return None
    return own[solid].mean() / max(other[solid].mean(), 1e-6), float(np.sqrt(np.square(own - other)[solid].mean())), own[solid].mean(), other[solid].mean()


def print_table(scenes, results, tuning, qualities):
    print(f"radius {tuning[0]:g}, falloff or thickness {tuning[1]:g}, power {tuning[2]:g}, gun's radius {tuning[3]:g}: share of the game's darkening (rms)")
    print(f"{'':20}{'the game, medium':>18}" + "".join(f"{quality:>18}" for quality in qualities))
    groups = {}
    for (name, fov), scene in scenes.items():
        kind = "Bistro" if name in Bistro.VIEWS else "rooms"
        solid = ~scene.sky & ~scene.gun
        for low, high in DISTANCES:
            groups.setdefault((kind, fov, f"{low:g} to {high:g} m"), []).append((name, fov, solid & (scene.depth >= low) & (scene.depth < high)))
        if scene.gun.any():
            groups.setdefault(("gun", fov, ""), []).append((name, fov, scene.gun))
    for (kind, fov, distance), members in sorted(groups.items(), key=lambda item: (item[0][0], item[0][1])):
        cells, mean = [], None
        for quality in qualities:
            rows = [row for name, view, where in members if (row := compare(results[name, view][tuning], results[name, view][quality], where))]
            if not rows:
                continue
            own, game = np.mean([row[2] for row in rows]), np.mean([row[3] for row in rows])
            mean = game if quality == "medium" else mean
            cells.append(f"{own / game:10.2f} ({np.mean([row[1] for row in rows]):.3f})")
        if cells:
            print(f"{kind:7}{fov:3} {distance:9}{mean:18.3f}" + "".join(f"{cell:>18}" for cell in cells))


def search(bench, scenes, quality):
    """Of what is 2 to 8 m away. The power is put on the image here, so only the tuning's own run has what it does to the history and the filter."""
    is_gtvbao = bench.method == "GTVBAO"
    shapes = list(itertools.product((1.2, 2.0, 3.0, 4.0, 6.0), (0.1, 0.2, 0.35)) if is_gtvbao else itertools.product((1.2, 1.6, 2.0, 2.4, 3.0, 4.0, 5.0), (0.4, 0.615, 0.9)))
    found = {}
    for name in scenes:
        images = bench.run({name: scenes[name]}, [(radius, falloff, 1.0, bench.own[3]) for radius, falloff in shapes], (quality,))[name]
        where = ~scenes[name].sky & ~scenes[name].gun & (scenes[name].depth >= 2) & (scenes[name].depth < 8)
        solid = to_blocks(where.astype(F32)) > 0.99
        if solid.sum() >= 100:
            found[name] = {key: to_blocks(np.where(where, image, 1))[solid] for key, image in images.items()}
    rows = []
    for radius, falloff in shapes:
        for power in np.arange(0.2, 2.61, 0.1):
            row = []
            for name, images in found.items():
                # Blocks have means: close enough for the power of a smooth image
                own, game = 1 - images[radius, falloff, 1.0, bench.own[3]] ** power, 1 - images[quality]
                dark = np.argsort(-game)[:len(game) // 10]
                row.append((name[0] in Bistro.VIEWS, np.sqrt(np.square(own - game).mean()), own.mean(), game.mean(), own[dark].mean(), game[dark].mean()))
            rows.append((radius, falloff, power, np.array(row)))

    def summarize(values):
        return f"{values[:, 1].mean():.4f} {values[:, 2].mean() / values[:, 3].mean():5.2f} {values[:, 4].mean() / values[:, 5].mean():5.2f}"

    print(f"each: rms, share of the {quality} quality's darkening, the same of its darkest tenth")
    print(f"{'radius thickness power' if is_gtvbao else 'radius falloff power':24}{'all':20}{'rooms':20}{'Bistro':20}")
    kinds = [lambda values: values, *([lambda values: values[values[:, 0] == 0], lambda values: values[values[:, 0] == 1]] if len({name[0] in Bistro.VIEWS for name in found}) > 1 else [])]
    halves = lambda values: np.mean([values[values[:, 0] == kind, 1].mean() for kind in set(values[:, 0])])
    for title, chosen in (("the smallest rms", rows), ("with 0.9 to 1.1 of the darkening", [row for row in rows if 0.9 < row[3][:, 2].mean() / row[3][:, 3].mean() < 1.1])):
        print(title)
        for radius, falloff, power, values in sorted(chosen, key=lambda row: halves(row[3]))[:12]:
            print(f"{radius:6g}{falloff:8g}{power:6.1f}    " + "".join(f"{summarize(kind(values)):20}" for kind in kinds))
    print("the best power of each radius and falloff")
    for shape in shapes:
        radius, falloff, power, values = min((row for row in rows if row[:2] == shape), key=lambda row: halves(row[3]))
        print(f"{radius:6g}{falloff:8g}{power:6.1f}    " + "".join(f"{summarize(kind(values)):20}" for kind in kinds))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder")
    parser.add_argument("--search", nargs="?", const="medium", choices=Eternal.GENERATORS)
    parser.add_argument("--bistro", action="store_true")
    parser.add_argument("--rooms", action="store_true")
    parser.add_argument("--size", type=int, nargs=2, default=(1920, 1080))
    parser.add_argument("--method", choices=Eternal.METHODS, default="XeGTAO")
    parser.add_argument("--tuning", type=float, nargs=4, action="append")
    parser.add_argument("--sixteen", action="store_true")
    arguments = parser.parse_args()
    with tempfile.TemporaryDirectory() as output:
        bench, scenes, size = Bench(arguments.folder, output, arguments.sixteen, arguments.method), {}, tuple(arguments.size)
        if not arguments.bistro:
            scenes |= {(name, fov): scene for fov in FOVS for name, scene in Eternal.make_scenes(size, *ROOMS, fov=fov).items()}
        if not arguments.rooms:
            scenes |= load_views(size)
        if arguments.search:
            return search(bench, scenes, arguments.search)
        tunings, results = [tuple(tuning) for tuning in arguments.tuning or [bench.own]], {}
        for name in scenes:
            results |= bench.run({name: scenes[name]}, tunings, Eternal.GENERATORS)
        for tuning in tunings:
            print_table(scenes, results, tuning, Eternal.GENERATORS)


if __name__ == "__main__":
    main()
