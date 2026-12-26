"""DOOM (2016): XeGTAO and GT-VBAO in place of the game's SSDO, on a GPU, without the game.

    python Check.py <folder with the game's shaders by hash, 667260E3.ps.spv ...> [nvidia | amd] [--cost]

The game's own SSDO and composite run on scenes made here (Ao.py) next to Luma's passes, compiled as Core does for Vulkan: what the inputs mean,
the rectangle below 100%, what the composite makes of the result, and how strong it is next to the game's. AoCheck.cpp has the C++ side, with
every reason to leave the draw to the game. Each card runs the game's shaders for it. --cost: only the GPU time at three resolutions. The GPU runs go through GpuLock.py.
VULKAN_SDK: for dxc and the loader. Needs Visual Studio."""
import argparse
import concurrent.futures
import os
import re
import sys
import tempfile
import time
import zlib

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Ao  # noqa: E402
import Native  # noqa: E402
import Spirv  # noqa: E402

F32 = np.float32
SIZE = (960, 540)
FRAMES = 24  # That a still scene's history has seen
METHODS = {1: "XeGTAO", 2: "GT-VBAO"}
# The medium SSDO and the composite that the game has for each card
GAME_SHADERS = {"nvidia": ("D14D1036.cs", "D4A69060.cs"), "amd": ("0BD6BE05.cs", "7D3EBCF7.cs")}
SSDO_BINDINGS = {"samp_viewdepthmap": 3, "samp_tex0": 4, "samp_tex3": 5, "samp_tex2": 6, "samp_tex1": 7}
JITTERS = [(0, -1 / 6), (-1 / 4, 1 / 6), (1 / 4, -7 / 18), (-3 / 8, -1 / 18), (1 / 8, 5 / 18), (-1 / 8, -5 / 18), (3 / 8, 1 / 18), (-7 / 16, 7 / 18)]  # Halton's first 8, 2 and 3
failures = 0


def check(name, passed, detail=""):
    global failures
    print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
    failures += not passed


def check_hashes(folder):
    """The mod's lists against the game's shaders: their kind, their hash and the bindings that the callbacks read"""
    with open(os.path.join(Ao.LUMA2, "Source", "Games", "DOOM 2016", "Main.cpp"), encoding="utf-8") as file:
        source = file.read()
    for name, count, stage, bindings in (("SSDO", 6, "ps", SSDO_BINDINGS), ("SSDO_CS", 6, "cs", SSDO_BINDINGS | {"ib_uavssdo": 8}), ("SSDO_COMPOSITE", 2, "ps", {"samp_tex4": 1}), ("SSDO_COMPOSITE_CS", 2, "cs", {"samp_tex4": 3})):
        hashes = re.findall("0x([0-9A-F]{8})", re.search(rf" {name} = {{(.*?)}};", source).group(1))
        wrong = []
        for shader in hashes:
            path = os.path.join(folder, f"{shader}.{stage}.spv")
            if not os.path.exists(path):
                wrong.append(f"{shader} isn't the game's")
                continue
            with open(path, "rb") as file:
                if zlib.crc32(file.read()) != int(shader, 16):
                    wrong.append(f"{shader} has another hash")
            module = Spirv.Shader(path)
            found = {module.names.get(variable): module.decorations.get(variable, {}).get(33) for variable in module.variables}
            wrong += [f"{shader} {key} at {found.get(key)}" for key, binding in bindings.items() if found.get(key) != binding]
        check(f"{name}: {count} of the game's shaders with the bindings that the mod reads", len(set(hashes)) == count and not wrong, ", ".join(wrong))


def blocks(image, length=6):
    height, width = (side // length * length for side in image.shape)
    return image[:height, :width].reshape(height // length, length, width // length, length).mean((1, 3))


def get_rays(camera, size, offset):
    """At a depth of 1, through each 2x2 of pixels, `offset` pixels from its corner"""
    y, x = np.mgrid[:size[1]:2, :size[0]:2] + offset
    return np.stack([(2 * x / size[0] - 1) * camera.x, (1 - 2 * y / size[1]) * camera.y, np.full(x.shape, -1.0)], 2)


def rms(values):
    return float(np.sqrt(np.mean(np.square(values, dtype=np.float64))))


def decode_r11(texels):
    bits = texels & 0x7FF
    return np.where(bits >> 6, np.exp2((bits >> 6).astype(F32) - 15) * (1 + (bits & 63) / 64), (bits & 63) / 64 * 2.0 ** -14)


class Bench:
    def __init__(self, folder, output, shaders, programs, gpu):
        self.output, self.shaders, self.programs, self.gpu = output, shaders, programs, gpu
        self.references = {}
        self.ssdo, self.composite = (os.path.join(folder, shader) for shader in GAME_SHADERS[gpu])
        self.job = Ao.Job(output)

    def add(self, scene, full_size=None, radii=Ao.RADII):
        frame = Ao.Frame(scene, full_size, radii=radii)
        frame.add_to(self.job)
        return frame

    def game(self, frame, frame_number=0):
        return self.read(Ao.run_game(self.job, frame, self.ssdo, frame_number))

    def run(self, frames, method, names=("result",), last=1, marks=False):
        """A row of frames, or FRAMES of the same one. Returns {name: image} of the last one, or that of the last ones."""
        frames = frames if isinstance(frames, list) else [frames] * FRAMES
        inputs = Ao.make_inputs(self.programs["AoCheck"], self.output, frames, method)
        size = inputs[0].size
        module = Ao.Module(self.job, size, inputs[0].lut)
        images = [Ao.make_images(self.job, frames[0], size) for _ in range(last)]
        for i, (frame, own) in enumerate(zip(frames, inputs)):
            Ao.run_luma(self.job, frame, self.shaders, own, method == 2, images[(i - len(frames)) % last], module, marks and i == len(frames) - 1)
        found = [{name: self.read(image[name]) for name in names} for image in images]
        return found[0] if last == 1 else found

    def reference(self, frame, method):
        """What the scene's own size and many samples make of it. Images to average."""
        key = (id(frame), method)
        if key not in self.references:
            scene = frame.scene
            depth = np.minimum(np.where(scene.arms, scene.depth * Ao.NEAR / 512, scene.depth), Ao.FAR).astype(F32)
            depth, normals = self.job.image(Ao.R32F, depth), self.job.image(Ao.RG8_SNORM4, np.append(scene.normals * [1, 1, -1], np.zeros((*depth.shape, 1)), 2))
            self.references[key] = []
            noises = Ao.make_inputs(self.programs["AoCheck"], self.output, [frame] * 8, method, 4, True)
            module = Ao.Module(self.job, frame.size, noises[0].lut)
            for inputs in noises:
                image = self.job.image(Ao.R16F, size=frame.size)
                Ao.run_core(self.job, self.shaders, inputs, method == 2, {"depth": depth, "normals": normals, "visibility": image}, module, False)
                self.references[key].append(self.read(image))
        return self.references[key]

    def compose(self, frame, occlusion):
        """The game's composite: 0.25 of diffuse light in the image that it writes, no specular light"""
        high = np.array([[0, 0, 1 / frame.full[0], 1 / frame.full[1]], [1, Ao.VISIBLE_DISTANCE, 2, 4], [0] * 4], F32)
        black, image = self.job.image(Ao.RGBA32F, np.zeros((1, 1, 4), F32)), self.job.image(Ao.R11F, size=frame.full)
        other = self.job.image(Ao.R11F, size=frame.full)
        groups = [(side + 7) // 8 for side in frame.size]
        self.job.run((self.composite, "main"), groups, {0: ("U", self.job.buffer(high.tobytes())), 1: ("U", self.job.buffer(np.ones((16, 4), F32).tobytes())), 2: ("P", frame.depth), 3: ("C", occlusion), 4: ("C", black), 5: ("C", black), 6: ("C", black), 7: ("C", black), 8: ("I", image), 9: ("I", other)})
        return self.read(image)

    def read(self, image):
        self.job.read(image)
        return image

    def execute(self):
        return self.job.execute(self.programs["GpuRun"], self.gpu, validates=os.path.exists(os.path.join(os.environ["VULKAN_SDK"], "Bin", "VkLayer_khronos_validation.dll")))[0]


def check_shaders(folder, output, shaders, programs, gpu):
    bench = Bench(folder, output, shaders, programs, gpu)
    scenes = Ao.make_scenes(SIZE)
    camera = Ao.Camera(SIZE)

    # What the inputs mean: a plane occludes nothing for the game with these normals and depths, and does with others
    plane = Ao.trace(camera, SIZE, [((0.3, 1, 0.2), -87)])
    turned = Ao.Scene(camera, plane.depth, plane.normals * [1, -1, 1] @ np.array([[0, 0, 1], [0, 1, 0], [1, 0, 0]]))
    plane_game, turned_game = bench.game(bench.add(plane)), bench.game(bench.add(turned))

    # The strength, with the game's four noises
    strengths = {}
    for name, scene in scenes.items():
        frame = bench.add(scene)
        strengths[name] = [bench.game(frame, i) for i in range(4)], {method: bench.run(frame, method, ("result", "half", "depth", "normals") if method == 1 else ("result", "half")) for method in METHODS}
        if name == "crates":
            crates = frame
    # The fence is about a pixel wide: the frames of a jitter period together
    phases = [bench.add(Ao.make_scenes(SIZE, "fence", camera=Ao.Camera(SIZE, jitter=jitter))["fence"]) for jitter in JITTERS]
    fence = [bench.game(frame, i % 4) for i, frame in enumerate(phases)], {method: [image["half"] for image in bench.run(phases * 3, method, ("half",), last=len(phases))] for method in METHODS}
    composites = {method: bench.compose(crates, strengths["crates"][1][method]["result"]) for method in METHODS}

    # Right in front of a wall, with and without the arms
    walls = [Ao.trace(camera, SIZE, [((0, 1, 0), -87), ((0, 0, 1), -30)], arms=arms) for arms in (Ao.ARMS, ())]
    wall_frames = [bench.add(wall) for wall in walls]
    occluded = {method: [bench.run(frame, method)["result"] for frame in wall_frames] for method in METHODS}

    # Below 100%: odd sizes, with a wall right in front of the camera next to the scene
    small = Ao.make_scenes((557, 313), "crates")["crates"]
    alone, beside = bench.add(small), bench.add(small, SIZE)
    scaled = {method: (bench.run(alone, method), bench.run(beside, method, ("result", "half"))) for method in METHODS}
    scaled_composites = {method: bench.compose(beside, scaled[method][1]["result"]) for method in METHODS}

    # Emissive surfaces, the sky and the fade
    left = np.zeros(SIZE[::-1], bool)
    left[:, :SIZE[0] // 2] = True
    corridor = scenes["corridor"]
    half_masked = bench.add(Ao.Scene(camera, corridor.depth, corridor.normals, left))
    masked = {method: bench.run(half_masked, method) for method in METHODS}
    far = Ao.Scene(camera, corridor.depth * 40, corridor.normals)
    far_frame, open_frame = bench.add(far, radii=[radius * 40 for radius in Ao.RADII]), bench.add(Ao.trace(camera, SIZE, [((0, 1, 0), -87)]))
    fades = {method: bench.run(far_frame, method) for method in METHODS}
    sky = {method: bench.run(open_frame, method, ("result", "depth")) for method in METHODS}

    single = {method: bench.run([crates], method)["result"] for method in METHODS}
    last = {method: [image["result"] for image in bench.run(crates, method, last=8)] for method in METHODS}
    truths = {method: bench.reference(crates, method) for method in METHODS}
    found = bench.execute()

    check("the game's SSDO takes the scenes' depth and world space octahedral normals as they are meant", found[plane_game].mean() > 0.995 and found[turned_game].mean() < 0.9,
          f"visibility of a plane {found[plane_game].mean():.4f}, with other normals {found[turned_game].mean():.3f}")
    depth_error, normal_error, arms_error = 0, 0, 0
    for name, scene in scenes.items():
        images = strengths[name][1][1]
        depth, normals = found[images["depth"]], found[images["normals"]]
        # Of the first pixel of each 2x2, moved on its plane to the middle of them
        first = scene.normals[::2, ::2]
        to_middle = (first * get_rays(scene.camera, SIZE, 0.5)).sum(2) / (first * get_rays(scene.camera, SIZE, 1.0)).sum(2)
        expected, arms = scene.depth[::2, ::2] * np.clip(to_middle, 0.95, 1.05), scene.arms[::2, ::2]
        world = ~arms
        depth_error = max(depth_error, np.abs(depth / expected - 1)[world & (expected < 5000)].max())
        normal_error = max(normal_error, np.abs(normals[..., :3] - first * [1, 1, -1]).max())
        if arms.any():
            arms_error = np.abs(depth / expected * 512 / Ao.NEAR - 1)[arms].max()
            check("the arms are all in front of the near plane, the rest behind it", depth[arms].max() < 0.99 * Ao.NEAR <= depth[world].min())
    check("view depth and view space normals (z away from the camera) are the scenes'", depth_error < 1e-3 and normal_error < 0.012 and arms_error < 1e-3, f"off by {depth_error:.1e}, {normal_error:.4f}, the arms' depth {arms_error:.1e}")

    for method, name in METHODS.items():
        ratios, errors = {}, {}
        for scene_name, (games, ours) in strengths.items():
            # As the composite has it on diffuse light
            game = blocks(np.mean([found[image] ** 2 for image in games], 0))
            luma = blocks(found[ours[method]["half"]] ** 2)
            if scene_name == "fence":
                game, luma = (blocks(np.mean([found[image] ** 2 for image in images], 0)) for images in (fence[0], fence[1][method]))
            arms = blocks(scenes[scene_name].arms[::2, ::2].astype(F32))
            where = arms > 0.99 if scene_name == "arms" else arms < 0.01
            ratios[scene_name] = (1 - luma)[where].mean() / (1 - game)[where].mean()
            errors[scene_name] = np.sqrt(((luma - game)[where] ** 2).mean())
        world = np.mean([ratio for scene_name, ratio in ratios.items() if scene_name != "arms"])
        check(f"{name}: about as dark as the game's", 0.85 < world < 1.25 and 0.6 < ratios["arms"] < 1.1 and max(errors.values()) < 0.05,
              f"{world:.2f} of its darkening, " + ", ".join(f"{scene_name} {ratios[scene_name]:.2f} (rms {errors[scene_name]:.3f})" for scene_name in ratios))

        result, half = found[strengths["crates"][1][method]["result"]], found[strengths["crates"][1][method]["half"]]
        composed, solid = decode_r11(found[composites[method]]) / 0.25, scenes["crates"].depth < 5000
        check(f"{name}: the game's composite makes its square of the full size image, pixel for pixel", np.abs(composed - result ** 2)[solid].max() < 0.02 and result.min() < 0.7, f"off by {np.abs(composed - result ** 2)[solid].max():.4f}, darkest {result.min():.2f}")
        check(f"{name}: the game's target has it at half the size", np.abs(half - result.reshape(SIZE[1] // 2, 2, SIZE[0] // 2, 2).mean((1, 3))).max() < 0.003)

        difference = np.abs(found[occluded[method][0]] - found[occluded[method][1]])[~walls[0].arms].max()
        check(f"{name}: the arms don't occlude the world", difference < 0.015, f"off by {difference:.4f} on a wall behind them")

        exact = found[scaled[method][0]["result"]]
        rectangle, rectangle_half = (found[scaled[method][1][key]] for key in ("result", "half"))
        width, height = small.size
        # The last pixels of an odd size are half outside: they have the scene's edge
        edges = np.pad(exact, ((0, height % 2), (0, width % 2)), mode="edge")
        edges = edges.reshape(edges.shape[0] // 2, 2, edges.shape[1] // 2, 2).mean((1, 3))
        outside = np.ones(rectangle.shape, bool)
        outside[:height, :width] = False
        half_outside = np.ones(rectangle_half.shape, bool)
        half_outside[:(height + 1) // 2, :(width + 1) // 2] = False
        check(f"{name}: below 100% the scene's rectangle doesn't see what is next to it, nothing else is written",
              (rectangle[:height, :width] == exact).all() and np.abs(rectangle_half[:(height + 1) // 2, :(width + 1) // 2] - edges).max() < 0.003 and np.ptp(rectangle[outside]) == 0 and np.ptp(rectangle_half[half_outside]) == 0)
        composed = decode_r11(found[scaled_composites[method]])[:height, :width] / 0.25
        check(f"{name}: and the composite finds it there", np.abs(composed - exact ** 2)[small.depth < 5000].max() < 0.02)

        image = found[masked[method]["result"]]
        check(f"{name}: none where the game wants none", (image[~left] == 1).all() and image[left].min() < 0.8)
        fade = found[fades[method]["result"]]
        near_part, far_part = far.depth < Ao.VISIBLE_DISTANCE - 256, far.depth >= Ao.VISIBLE_DISTANCE
        check(f"{name}: it fades out at the game's distance", (fade[far_part] == 1).all() and fade[near_part].min() < 0.8 and far_part.any())
        open_sky = np.repeat(np.repeat(found[sky[method]["depth"]] > 20000, 2, 0), 2, 1)
        check(f"{name}: none in the sky", open_sky.any() and (found[sky[method]["result"]][open_sky] == 1).all())

        truth = np.mean([found[image] for image in truths[method]], 0)
        images = np.stack([found[image] for image in last[method]])
        solid = scenes["crates"].depth < 5000
        first, settled, flicker = rms((found[single[method]] - truth)[solid]), rms((images.mean(0) - truth)[solid]), rms(images.std(0)[solid])
        check(f"{name}: with its history it's what many samples at the full size make of it, and stays still", settled < min(first, 0.01) and flicker < 0.002, f"one frame {first:.4f}, then {settled:.4f}, flicker {flicker:.4f}")
    first, second = (found[strengths["columns"][1][method]["result"]] for method in METHODS)
    check("the two methods aren't the same", np.abs(first - second).max() > 0.05)


def print_cost(folder, output, shaders, programs, gpu):
    for size in ((1920, 1080), (2560, 1440), (3840, 2160)):
        scene = Ao.make_scenes(size, "crates")["crates"]
        times = {}
        for method in (0, *METHODS):
            bench = Bench(folder, output, shaders, programs, gpu)
            frame = bench.add(scene)
            if method:
                bench.run(frame, method, (), marks=True)
            else:
                bench.game(frame)
            times[METHODS.get(method, "the game's medium SSDO")] = bench.job.execute(programs["GpuRun"], gpu, 200 if gpu == "nvidia" else 20)[1]
        print(f"{size[0]}x{size[1]}: " + "; ".join(f"{name} {sum(spans) / 1000:.2f} ms" + (f" (inputs, depths, main, denoise, apply: {spans})" if len(spans) > 1 else "") for name, spans in times.items()))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder")
    parser.add_argument("gpu", nargs="?", choices=GAME_SHADERS, default="nvidia")
    parser.add_argument("--cost", action="store_true")
    arguments = parser.parse_args()
    started = time.perf_counter()
    with tempfile.TemporaryDirectory() as output:
        with concurrent.futures.ThreadPoolExecutor() as pool:
            native = pool.submit(Native.run, output, [os.path.join(HERE, "AoCheck.cpp")])
            runner = pool.submit(Native.run, output, [os.path.join(HERE, "GpuRun.cpp")])
            shaders = [pool.submit(Ao.compile_shaders, output, development) for development in (0, 1)]
            failed, printed = native.result()
            check("AoCheck.cpp builds without warnings and passes", failed == 0, "" if failed == 0 else printed)
            built, printed = runner.result()
            assert built is not None, printed
            shaders = [compiled.result() for compiled in shaders][0]
        programs = {name: os.path.join(output, name + ".exe") for name in ("AoCheck", "GpuRun")}
        if arguments.cost:
            print_cost(arguments.folder, output, shaders, programs, arguments.gpu)
        else:
            check_hashes(arguments.folder)
            check_shaders(arguments.folder, output, shaders, programs, arguments.gpu)
    print(f"{failures} failed, {time.perf_counter() - started:.1f} s")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
