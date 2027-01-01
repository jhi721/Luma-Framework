"""DOOM Eternal: XeGTAO and GT-VBAO in place of the game's directional occlusion, on the GPU, without the game.

    python Check.py <folder with the game's SPIR-V, <hash>.cs.spv> <the same with the names in it> [--gpu nvidia | amd] [--mutations [1/4]] [--quiet]

The game's own occlusion, its temporal pass and its downsampled depth run on scenes made here (Eternal.py) next to Luma's passes, compiled as Core does for
Vulkan, on both cards, with each of the game's three qualities. EternalAoCheck.cpp has the C++ side. A card that isn't there is a failure.
--mutations: also that each of a list of bugs fails a check, on the first card. With a share, like 1/4, only that part of the bugs and nothing
without them: four processes at once, one for each quarter, are faster than one. Fit.py has how strong the occlusion is. VULKAN_SDK: for dxc and the loader. Needs Visual Studio."""
import argparse
import concurrent.futures
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Eternal  # noqa: E402
import Native  # noqa: E402
from Eternal import Ao, FLOOR, GUN, make_camera  # noqa: E402

F32 = np.float32
SIZE = (640, 360)
FRAMES = 16
GPUS = ("nvidia", "amd")
MARKER = 1.0  # A motion from here on is none
OCCLUSION_PLACES = {"AO_CONSTANTS": "viewUniforms", "AO_HALF_DEPTH": "viewdepthdownres2xmapmaxz", "AO_OUTPUT": "uavssdo"}
# Where the header says that the game's images are: {shaders: {the header's name: the shader's}}
PLACES = {("9CBF7A73", "E16AF1A5", "84BF7890"): OCCLUSION_PLACES, ("39ADDD18",): {"AO_TEMPORAL_OUTPUT": "uavssdo"}, ("10141B7F", "E107C3AA"): {"AO_GEO_IDS": "viewgeoidsmap"},
          ("F5FCEACE", "1FEE4474"): {"AO_FILLED_VELOCITY": "viewvelocitymap"}}


def load_tool(folder):
    spec = importlib.util.spec_from_file_location(folder, os.path.join(HERE, "..", folder, "Check.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


Occlusion = load_tool("EternalOcclusionCheck")  # Its read_layout and replace_all


def quads(image):
    """The 2x2 pixels behind each of half the size"""
    height, width = image.shape[0] // 2, image.shape[1] // 2
    return image[:height * 2, :width * 2].reshape(height, 2, width, 2, -1).swapaxes(1, 2).reshape(height, width, 4, -1).squeeze()


def rms(values):
    return float(np.sqrt(np.square(values).mean()))


def shrink(where, pixels=3):
    """Without what is that near to its edge"""
    for _ in range(pixels):
        padded = np.pad(where, 1)
        where = where & padded[2:, 1:-1] & padded[:-2, 1:-1] & padded[1:-1, 2:] & padded[1:-1, :-2]
    return where


class Run:
    """The checks of one card and method: what they draw, then what they look at. What is the same for both methods is checked with the first one."""

    def __init__(self, folder, shaders, game, program, gpu, method, runner):
        self.job, self.shaders, self.game, self.program, self.gpu, self.method, self.runner = Ao.Job(folder), shaders, game, program, gpu, method, runner
        self.later, self.lines, self.texels = [], [], {}
        shared = (self.draw_inputs, self.draw_near, self.draw_velocity, self.draw_zoom, self.draw_encoding) if method == Eternal.METHODS[0] else ()
        for draw in (*shared, self.draw_open, self.draw_rubbish, self.draw_still, self.draw_moving, self.draw_resized, self.draw_sizes, self.draw_strength):
            draw()

    def check(self, name, passed, detail=""):
        self.lines.append(f"{'ok  ' if passed else 'FAIL'} {self.gpu}, {self.method}: {name}{': ' + detail if detail else ''}")

    def read(self, image):
        """Halves of four channels go through a copy, which GpuRun can read"""
        if self.job.images[image][0] == Eternal.RGBA16F:
            image = Eternal.run_copy(self.job, self.shaders, image)
        self.job.read(image)
        return image

    def execute(self):
        self.texels, _ = self.job.execute(self.runner, self.gpu, validates=True)
        for look in self.later:
            look(lambda image: self.texels[image])
        return self.lines

    def frame(self, scene, index=0, half=None):
        """With the game's downsampled depth"""
        frame = Eternal.Frame(scene, half, index)
        frame.add_to(self.job)
        Eternal.run_downsample(self.job, frame, self.game[Eternal.DOWNSAMPLE])
        return frame

    def inputs(self, frames, tuning=Eternal.Tuning()):
        return Eternal.make_inputs(self.program, self.job.folder, frames, tuning, self.method)

    def luma(self, size, lut, history=None):
        return Eternal.Luma(self.job, self.shaders, size, lut, history, self.method)

    def consume(self, images, frame, corners=False):
        return self.read(Eternal.run_consumer(self.job, self.shaders, images, frame.normals, frame.size, corners))

    def settle(self, scene, count=FRAMES):
        """A still scene's images"""
        frame = self.frame(scene)
        inputs = self.inputs([frame] * count)
        luma = self.luma(frame.half, inputs[0].lut)
        return [luma.run(frame, item, i == 0) for i, item in enumerate(inputs)], frame

    # ---- The mod's first pass ----

    def draw_inputs(self):
        camera = make_camera(SIZE)
        crate = ((-1.2, 0.5 - Eternal.EYES, -4), (0.5, 0.5, 0.5), 0.5)
        scene = Eternal.trace(camera, SIZE, [FLOOR], [crate, ((1.5, 0, -6), (0.6, 2, 0.6), 0.2)], gun=GUN)
        only = Eternal.trace(camera, SIZE, [], [crate])
        moves = ~only.sky & (np.abs(scene.depth - only.depth) < 1e-4)
        scene.velocity = Ao.get_velocity(scene, [(moves, (0.05, 0.02, 0.0))])
        scene.velocity = np.where(moves[..., None], scene.velocity, 1)
        scene.visible_distance = 14.0
        frame = self.frame(scene)
        item = self.inputs([frame])[0]
        luma = self.luma(frame.half, item.lut)
        luma.run(frame, item)
        half, depth, normals, motion = (self.read(image) for image in (frame.levels[0], luma.images["depth"], luma.images["normals"], luma.images["motion"]))

        def look(get):
            sky, gun = quads(scene.sky), quads(scene.gun)
            far = quads(np.where(scene.sky, 1e9, scene.depth)).max(-1)
            world, all_gun = ~gun.any(-1) & ~sky.any(-1), gun.all(-1)
            expected = Eternal.to_raw(far)
            self.check("the game's half depth is the farthest of four, without the gun's bias", np.abs(get(half) - expected)[~sky.any(-1) & (world | all_gun)].max() < 2e-7)
            self.check("the depth is the scene's in meters", np.abs(get(depth) / far - 1)[world].max() < 1e-3, f"off by {np.abs(get(depth) / far - 1)[world].max():.1e} of it")
            self.check("the gun's depth is in front of the near plane, nothing else's is", get(depth)[all_gun].max() < Eternal.NEAR < get(depth)[~gun.any(-1)].min())
            flat = shrink(world & (np.ptp(quads(scene.normals), axis=-2).max(-1) < 1e-6))
            # A surface's own pixels around it
            same = quads(scene.normals)[:, :, 0]
            for axis in (0, 1):
                for step in (1, 2, -1, -2):
                    flat &= (np.roll(same, step, axis) * same).sum(-1) > 0.9999
            cosine = -(get(normals)[..., :3] * (same * [1, 1, -1])).sum(-1)
            angle = np.degrees(np.arccos(np.clip(np.abs(cosine), 0, 1)))[flat]
            facing = (get(normals)[..., :3] * (same * [1, 1, -1])).sum(-1)[flat].min()
            self.check("the normals are the surfaces', towards the camera", facing > 0.9 and np.quantile(angle, 0.99) < 2, f"{np.quantile(angle, 0.99):.2f} degrees off at most on 99%")
            share = np.clip((14.0 - far) / 5, 0, 1)
            self.check("the occlusion ends at the game's distance, over 5 m", np.abs(get(normals)[..., 3] - share)[world].max() < 2e-3 and 0.1 < share[world].mean() < 0.9)
            self.check("there's none in the sky", (get(normals)[..., 3][sky.any(-1)] == 0).all())
            moving, still = quads(moves).all(-1), ~quads(moves).any(-1)
            # The texel that the mod reads of the four
            wanted = -quads(scene.velocity)[:, :, 0]
            self.check("what moves has its own motion, backwards", moving.sum() > 500 and np.abs(get(motion) - wanted)[moving].max() < 1e-4, f"off by {np.abs(get(motion) - wanted)[moving].max():.1e}")
            self.check("the rest has the camera's", (get(motion)[still] >= MARKER).all())

        self.later.append(look)

    def draw_near(self):
        """Nearer than any depth that the gun has, and not the gun"""
        scene = Eternal.trace(make_camera(SIZE), SIZE, [((0.2, 0.1, 1), -1.0)])
        frame = self.frame(scene)
        item = self.inputs([frame])[0]
        luma = self.luma(frame.half, item.lut)
        luma.run(frame, item)
        depth = self.read(luma.images["depth"])

        def look(get):
            far = quads(scene.depth).max(-1)
            self.check("a wall as near as the gun isn't the gun", far.max() < 1.9 and np.abs(get(depth) / far - 1).max() < 1e-3, f"at {far.min():.2f} to {far.max():.2f} m")

        self.later.append(look)

    def draw_velocity(self):
        """An odd size that is halved upwards, with one of the four pixels standing still here and there"""
        size, half = (65, 37), (33, 19)
        scene = Eternal.trace(make_camera(size), size, [((0.3, 1.0, 0.2), -2.0)])
        moved, shape = 0.25, scene.depth.shape
        y, x = np.mgrid[:shape[0], :shape[1]]
        # The first to the fourth pixel of a quad, or none
        still = (x // 2 + y // 2 * 3) % 5 == x % 2 + y % 2 * 2
        scene.velocity = np.where(still[..., None], [1.0, 1.0], [moved, moved])
        slanted = self.frame(scene, half=half)
        item = self.inputs([slanted])[0]
        luma = self.luma(half, item.lut)
        luma.run(slanted, item)
        motion, normals = self.read(luma.images["motion"]), self.read(luma.images["normals"])
        # Depth that gets larger to the right and downwards: the last pixels' farthest is a shorter step away
        slopes = []
        for normal in ((-0.8, 0.1, 1.0), (0.1, 0.8, 1.0)):
            plane = Eternal.trace(make_camera((383, 215)), (383, 215), [(normal, -2.5)])
            frame = self.frame(plane, half=(192, 108))
            item = self.inputs([frame])[0]
            luma = self.luma(frame.half, item.lut)
            luma.run(frame, item)
            slopes.append((np.array(normal) / np.linalg.norm(normal) * [1, 1, -1], self.read(luma.images["normals"])))

        def look(get):
            padded = np.pad(still, ((0, 1), (0, 1)), "edge")
            any_still = padded.reshape(half[1], 2, half[0], 2).any((1, 3))
            # The last ones read a pixel twice
            whole = np.s_[:-1, :-1]
            self.check("a pixel of the four that stands still is enough", (get(motion)[whole][any_still[whole]] >= MARKER).all() and (get(motion)[whole][~any_still[whole]] < 0).all(), f"{any_still[whole].mean():.0%} of them")
            wanted = -moved * np.array(size) / (np.array(half) * 2)
            off = np.abs(get(motion)[whole][~any_still[whole]] - wanted).max()
            self.check("at an odd size the motion is of the occlusion's UV", off < 3e-4, f"off by {off:.1e}")
            worst = 0
            for normal, image in slopes:
                found = get(image)[..., :3]
                angle = np.degrees(np.arccos(np.clip((found / np.linalg.norm(found, axis=-1, keepdims=True) * normal).sum(-1), -1, 1)))
                worst = max(worst, angle[get(image)[..., 3] > 0].max())
            self.check("the last column and row of an odd size have the same normals", worst < 0.5, f"{worst:.2f} degrees off at most")

        self.later.append(look)

    # ---- What the game's shaders read ----

    def draw_encoding(self):
        scene = Eternal.make_scenes(SIZE, "corridor")["corridor"]
        frame = self.frame(scene)
        item = self.inputs([frame])[0]
        luma = self.luma(frame.half, item.lut)
        luma.run(frame, item)
        own = self.job.buffer(item.constants)
        shape = frame.half[::-1]
        encode = lambda visibility, of=luma, constants=own: of.encode(self.job.image(Ao.R32F, visibility), of.images["normals"], constants)
        levels = [(level, self.consume([encode(np.full(shape, level, F32))], frame)) for level in (0.15, 0.25, 0.6, 0.95)]
        black = self.consume([encode(np.zeros(shape, F32))], frame)
        # What the game's image is where the mod can't widen it
        narrow = lambda level: self.consume([luma.encode(self.job.image(Ao.R32F, np.full(shape, level, F32)), luma.images["normals"], own, Ao.RGBA8)], frame)
        eight = [(level, narrow(level)) for level in (0.25, 0.6, 0.95, 1.0)]
        none = encode(np.ones(shape, F32))
        open_, open_corners, none = self.consume([none], frame), self.consume([none], frame, True), self.read(none)
        corners = self.consume([encode(np.full(shape, 0.25, F32))], frame, True)
        # Bars of a pixel, with an occlusion that has nothing to do with them
        bars = self.frame(Eternal.make_scenes(SIZE, "fence")["fence"])
        bars_item = self.inputs([bars])[0]
        bars_luma = self.luma(bars.half, bars_item.lut)
        bars_luma.run(bars, bars_item)
        wild = np.random.default_rng(3).uniform(0, 1, shape).astype(F32)
        wild_image, wild_normals = self.read(encode(wild, bars_luma, self.job.buffer(bars_item.constants))), self.read(bars_luma.images["normals"])
        to_world = scene.camera.view_to_world

        def look(get):
            normals = scene.normals
            crease = np.zeros(scene.depth.shape, bool)
            for axis in (0, 1):
                for step in (1, -1):
                    crease |= (np.roll(normals, step, axis) * normals).sum(-1) < 0.9
            crease[[0, -1]] = crease[:, [0, -1]] = False
            inside = shrink(~crease, 4)
            for level, image in levels:
                off = np.abs(get(image) - level)[inside].max()
                self.check(f"a visibility of {level} is what the light is multiplied with", off < 0.01, f"off by {off:.4f}")
            self.check("it's never darker than the game's", np.abs(get(black)[inside] - 0.13).max() < 0.002, f"{get(black)[inside].min():.3f} at least")
            for level, image in eight:
                off = np.abs(get(image) - level)[inside].max()
                # The game's own steps around there
                self.check(f"in an image of 8 bits a visibility of {level} is as close as that allows", off < (0.06 if level < 1 else 1e-6), f"off by {off:.4f}")
            self.check("without an occlusion it's exactly 1", (get(open_)[inside] == 1).all() and (get(open_corners)[inside] == 1).all() and np.isfinite(get(none)).all())
            # What keeps an image of 8 bits from darkening everything is too little to see in the corner
            least = min(get(open_).min(), get(open_corners).min())
            self.check("and almost so next to another wall", least > 0.99, f"{least:.4f} at least")
            seen = get(corners)[crease]
            self.check("no light in the corners: between two walls it's the walls'", abs(seen.mean() - 0.25) < 0.05, f"{seen.mean():.3f} of 0.25")
            direction = (get(wild_image)[..., :3] * 2 - 1) @ to_world * [1, 1, -1]
            own_normals = get(wild_normals)[..., :3]
            along = (direction * own_normals).sum(-1)
            across = np.linalg.norm(direction - own_normals * along[..., None], axis=-1)
            self.check("the direction never turns by more than 45 degrees", (across - np.maximum(along, 0)).max() < 5e-3, f"{(across - np.maximum(along, 0)).max():.4f} too long")
            self.check("the encoded image is from 0 to 1", get(wild_image).min() > -5e-4 and get(wild_image).max() < 1 + 5e-4, f"{get(wild_image).min():.4f} to {get(wild_image)[..., :3].max():.4f}")

        self.later.append(look)

    def draw_open(self):
        camera = make_camera(SIZE)
        floor = Eternal.trace(camera, SIZE, [FLOOR])
        images, frame = self.settle(floor, 8)
        image = self.consume(images[-1:], frame)
        gun = Eternal.trace(camera, SIZE, [FLOOR], gun=GUN)
        images, frame = self.settle(gun, 8)
        over = self.consume(images[-1:], frame)

        def look(get):
            near = ~floor.sky & (floor.depth < 40)
            self.check("nothing darkens an open floor", get(image)[near].min() > OPEN[self.method] and get(image)[near].mean() > 0.985, f"{get(image)[near].min():.3f} at least, {get(image)[near].mean():.4f} on average")
            around = ~gun.gun & near
            self.check("nor does the gun darken what is behind it", np.quantile(get(over)[around], 0.01) > 0.9 and get(over)[around].mean() > 0.985, f"{get(over)[around].mean():.3f}")
            own = 1 - get(over)[gun.gun].mean()
            self.check("the gun darkens itself", 0.02 < own < 0.12, f"by {own:.3f}")

        self.later.append(look)

    def draw_rubbish(self):
        scene = Eternal.make_scenes(SIZE, "crates 4")["crates 4"]
        scene.velocity = np.ones((*scene.depth.shape, 2))
        clean, frame = self.settle(scene, 6)
        clean = self.consume(clean[-1:], frame)
        spots = np.random.default_rng(5).integers((40, 40), (SIZE[1] - 40, SIZE[0] - 40), (12, 2))
        values = (np.nan, np.inf, -np.inf, -5.0, 7.0, 1e30)

        def spoil(image):
            for i, (y, x) in enumerate(spots):
                image[y & ~1:(y & ~1) + 2, x & ~1:(x & ~1) + 2] = values[i % len(values)]
            return image

        frame = self.frame(scene)
        inputs = self.inputs([frame] * 6)
        luma = self.luma(frame.half, inputs[0].lut)
        # Right in the half depth, whatever the game's pass would make of them, for one frame, and as velocities
        raw = quads(Eternal.to_raw(scene.depth)).min(-1)
        for i, (y, x) in enumerate(spots):
            raw[y // 2, x // 2] = values[i % len(values)]
        good, still = frame.levels[0], frame.velocity
        frame.levels[0], frame.velocity = self.job.image(Ao.R32F, raw), self.job.image(Ao.RG16F, spoil(scene.velocity.copy()))
        spoiled = [self.read(luma.run(frame, item)) for item in inputs[:1]]
        frame.levels[0], frame.velocity = good, still
        after = [luma.run(frame, item) for item in inputs[1:]]
        images, after = spoiled + [self.read(after[0])], self.consume(after[-1:], frame)

        def look(get):
            self.check("NaN, infinity and other rubbish in the depth and the velocity never reach the game", all(np.isfinite(get(image)).all() and 0 <= get(image).min() and get(image).max() <= 1 for image in images) and np.isfinite(get(after)).all())
            off = rms(get(after) - get(clean))
            self.check("and are gone five frames later", off < 0.02, f"off by {off:.4f}")

        self.later.append(look)

    # ---- The history ----

    def draw_still(self):
        scene = Eternal.make_scenes(SIZE, "crates 4")["crates 4"]
        images, frame = self.settle(scene)
        last = [self.consume([image], frame) for image in images[-4:]]
        # A new history in each frame
        frames = [self.frame(scene)]
        for i in range(1, 4):
            other = Eternal.Frame(scene, index=i * 10)
            other.__dict__.update({key: value for key, value in frames[0].__dict__.items() if key not in ("index", "constants")})
            frames.append(other)
        inputs = self.inputs(frames)
        luma = self.luma(frame.half, inputs[0].lut)
        single = [self.consume([luma.run(one, item)], frame) for one, item in zip(frames, inputs)]
        self.resets = [item.reset for item in inputs]

        def look(get):
            flicker = lambda found: float(np.mean([np.abs(get(a) - get(b)).mean() for a, b in zip(found, found[1:])]))
            with_it, without = flicker(last), flicker(single)
            self.check("a still image is still", all(self.resets) and with_it < 0.35 * without, f"changes by {with_it:.5f} a frame, {without:.5f} without the history")

        self.later.append(look)

    def draw_moving(self):
        planes, boxes = Eternal.make_crates(4)
        count = 14
        get_scene = lambda i: Eternal.trace(make_camera(SIZE, turn=0.012 * (i - count), move=(0.08 * (i - count), 0, 0.05 * (i - count))), SIZE, planes, boxes)
        frames = []
        for i in range(count + 1):
            frames.append(self.frame(get_scene(i), index=i))
        inputs = self.inputs(frames)
        luma = self.luma(frames[0].half, inputs[0].lut)
        images = [luma.run(frame, item) for frame, item in zip(frames, inputs)]
        moved, still = self.consume(images[-1:], frames[-1]), self.consume(self.settle(frames[-1].scene, 24)[0][-4:], frames[-1])
        # A crate that slides in front of a camera that stands
        camera = make_camera(SIZE)
        get_crate = lambda i: ((-0.9 + 0.09 * i, 0.5 - Eternal.EYES, -3.5), (0.5, 0.5, 0.5), 0.3)
        slides = []
        for i in range(count + 1):
            scene, only = Eternal.trace(camera, SIZE, planes, [get_crate(i)]), Eternal.trace(camera, SIZE, [], [get_crate(i)])
            where = ~only.sky & (np.abs(scene.depth - only.depth) < 1e-4)
            scene.velocity = Ao.get_velocity(scene, [(where, (0.09, 0.0, 0.0))])
            slides.append((self.frame(scene, index=i), where))
        inputs = self.inputs([frame for frame, _ in slides])
        luma = self.luma(slides[0][0].half, inputs[0].lut)
        images = [luma.run(frame, item) for (frame, _), item in zip(slides, inputs)]
        last, where = slides[-1]
        slid, stands = self.consume(images[-1:], last), self.consume(self.settle(last.scene, 24)[0][-4:], last)
        self.noise = [item.noise for item in inputs]

        def look(get):
            off = rms(get(moved) - get(still))
            self.check("with a camera that moves it's the still image", off < MOVING, f"off by {off:.4f}")
            off = rms((get(slid) - get(stands))[where])
            self.check("so it is on a crate that slides", off < SLIDING, f"off by {off:.4f}")
            self.check("each frame has another noise", len(set(self.noise)) == len(self.noise))

        self.later.append(look)

    def draw_zoom(self):
        """As with a weapon's: the field of view from 100 to 60 over 12 frames"""
        planes, boxes = Eternal.make_crates(4)
        frames = [self.frame(Eternal.trace(make_camera(SIZE, 100 - 40 * i / 12), SIZE, planes, boxes), index=i) for i in range(13)]
        inputs = self.inputs(frames)
        luma = self.luma(frames[0].half, inputs[0].lut)
        for frame, item in zip(frames, inputs):
            luma.run(frame, item)
        history = self.read(luma.module.history[inputs[-1].noise % 2])
        resets = sum(item.reset for item in inputs)

        def look(get):
            share = ((get(history)[..., 0].astype(int) & 31) > 8).mean()
            self.check("the history follows a zoom", resets == 1 and share > ZOOMED, f"on {share:.1%} of the pixels")

        self.later.append(look)

    def draw_resized(self):
        names, other_size = "crates 4", (480, 270)
        big, small = (Eternal.make_scenes(size, names)[names] for size in (SIZE, other_size))
        frames = [self.frame(big, index=0)] + [None] * 11
        for i in range(1, 12):
            frames[i] = Eternal.Frame(big, index=i)
            frames[i].__dict__.update({key: value for key, value in frames[0].__dict__.items() if key not in ("index", "constants")})
        after = self.frame(small, index=12)
        inputs = self.inputs([*frames, after])
        first = self.luma(frames[0].half, inputs[0].lut)
        for frame, item in zip(frames, inputs):
            first.run(frame, item)
        second = self.luma(after.half, inputs[0].lut, first)
        went_on = self.consume([second.run(after, inputs[-1])], after)
        history = self.read(second.module.history[inputs[-1].noise % 2])
        resets = inputs[-1].reset, self.inputs([after])[0].reset
        settled = self.consume(self.settle(small, 24)[0][-4:], after)

        def look(get):
            # How many frames each pixel's history has, of 12 at the other size
            counts = get(history)[..., 0].astype(int) & 31
            share, off = (counts > 8).mean(), rms(get(went_on) - get(settled))
            self.check("the history goes on at another resolution", resets == (0, 1) and share > 0.9, f"on {share:.1%} of the pixels")
            self.check("and is the same image", off < 0.01, f"off by {off:.4f}")

        self.later.append(look)

    # ---- Sizes and strength ----

    def draw_sizes(self):
        for size, half in (((641, 361), (320, 180)), ((641, 361), (321, 181)), ((1707, 961), (853, 481))):
            frame = Eternal.Frame(Eternal.trace(make_camera(size), size, [FLOOR]), half)
            item = self.inputs([frame])[0]
            constants = np.frombuffer(item.constants, F32)
            scale, offset, x, y = constants[12:14], constants[14:16], frame.scene.camera.x, frame.scene.camera.y
            # A pixel of the occlusion is in the middle of its four of the scene's
            uv = [(np.arange(half[i]) * 2 + 1) / size[i] for i in (0, 1)]
            rays = [(uv[0] * 2 - 1) * x, (1 - uv[1] * 2) * y]
            off = max(np.abs((np.arange(half[i]) + 0.5) / half[i] * scale[i] + offset[i] - rays[i]).max() for i in (0, 1))
            self.check(f"{size[0]} x {size[1]} with an occlusion of {half[0]} x {half[1]}: its pixels are in the middle of the scene's four", off < 1e-5, f"off by {off:.1e}")
        odd = Eternal.make_scenes((641, 361), "crates 4")["crates 4"]
        images, frame = self.settle(odd)
        found = [(1.0, self.consume(images[-4:], frame), frame)]
        for share in (1.0, 0.75, 0.5):
            size = tuple(round(side * share / 2) * 2 for side in (960, 540))
            images, frame = self.settle(Eternal.make_scenes(size, "crates 4")["crates 4"])
            found.append((share, self.consume(images[-4:], frame), frame))

        def look(get):
            odd, *others = [1 - get(image).mean() for _, image, _ in found]
            self.check("at 50 to 100% of 960 x 540 it's as dark", max(others) / min(others) < 1.1, ", ".join(f"{value:.4f}" for value in others))
            self.check("so it is at an odd size", 0.9 < odd / others[1] < 1.1, f"{odd:.4f}")

        self.later.append(look)

    def draw_strength(self):
        size, found = (960, 540), {}
        for name, scene in Eternal.make_scenes(size, "crates 3", "crates 4", "stairs").items():
            images, frame = self.settle(scene, 24)
            found[name] = self.consume(images[-8:], frame), {quality: self.consume(Eternal.run_game(self.job, frame, self.game, quality), frame) for quality in Eternal.GENERATORS}
        scene = Eternal.make_scenes(size, "gun")["gun"]
        images, frame = self.settle(scene, 24)
        gun, gun_pixels = (self.consume(images[-8:], frame), self.consume(Eternal.run_game(self.job, frame, self.game, "medium"), frame)), scene.gun

        def look(get):
            ours = np.mean([1 - get(own).mean() for own, _ in found.values()])
            for quality in Eternal.GENERATORS:
                share = ours / np.mean([1 - get(game[quality]).mean() for _, game in found.values()])
                low, high = STRENGTH[self.method][quality]
                self.check(f"crates and stairs are about as dark as with the game's {quality} quality", low < share < high, f"{share:.3f} of it")
            dark = np.mean([(1 - get(own))[get(game["medium"]) <= np.quantile(get(game["medium"]), 0.1)].mean() / (1 - get(game["medium"]))[get(game["medium"]) <= np.quantile(get(game["medium"]), 0.1)].mean() for own, game in found.values()])
            own, quality = get(gun[0]), get(gun[1])
            share = (1 - own[gun_pixels]).mean() / (1 - quality[gun_pixels]).mean()
            self.check("the gun is about as dark as with the game's medium quality", GUN_STRENGTH[self.method][0] < share < GUN_STRENGTH[self.method][1], f"{share:.3f} of it")
            self.check("so is the darkest tenth of the medium quality", DARK[self.method][0] < dark < DARK[self.method][1], f"{dark:.3f} of it")

        self.later.append(look)


MOVING, SLIDING, ZOOMED = 0.015, 0.015, 0.75
# Of the game's darkening with each method's tuning: change them with it
STRENGTH = {"XeGTAO": {"low": (1.04, 1.16), "medium": (1.09, 1.21), "high": (1.00, 1.11)}, "GTVBAO": {"low": (0.85, 0.95), "medium": (0.89, 0.99), "high": (0.81, 0.91)}}
DARK = {"XeGTAO": (0.76, 0.84), "GTVBAO": (0.55, 0.63)}
GUN_STRENGTH = {"XeGTAO": (1.22, 1.35), "GTVBAO": (1.34, 1.49)}
# GT-VBAO has no falloff, so the smaller mips of a depth seen at a slant darken a far floor a little: by 2% on average at 16 to 40 m
OPEN = {"XeGTAO": 0.97, "GTVBAO": 0.91}


def check_kernel():
    rays, live = Eternal.get_rays(1.5)[:16], Eternal.LIVE_RAYS
    return [f"{'ok  ' if np.abs(rays - live).max() < 2e-5 else 'FAIL'} the high quality's rays are a live frame's: off by {np.abs(rays - live).max():.1e}"]


def check_native(program, named):
    """The executable's own checks, and the header's places and offsets against the game's shaders"""
    ran = subprocess.run([program], capture_output=True, text=True)
    lines = [line for line in ran.stdout.splitlines() if line[:4] in ("ok  ", "FAIL")]
    words = [line.split() for line in ran.stdout.splitlines()]
    offsets, places = {word[1]: int(word[2]) for word in words if word[0] == "offset"}, {word[1]: (int(word[2]), int(word[3])) for word in words if word[0] == "binding"}
    if not lines or not offsets or not places:
        lines.append(f"FAIL the executable's checks ran: exit code {ran.returncode}")
    for shaders, names in PLACES.items():
        for shader in shaders:
            found, members = Occlusion.read_layout(os.path.join(named, shader + ".cs.spv"))
            wrong = [f"{name} at {places.get(name)}, not {found.get(key)}" for name, key in names.items() if places.get(name) != found.get(key)]
            if names is OCCLUSION_PLACES:
                wrong += [f"{name} at {offset}, not {members.get(name)}" for name, offset in offsets.items() if members.get(name) != offset]
            lines.append(f"{'FAIL' if wrong else 'ok  '} {shader}: its images and constants are where the header has them{': ' + ', '.join(wrong) if wrong else ''}")
    return lines


def build(output, replaced=None, text=""):
    """EternalAoCheck.exe with the header, or with one that has the replacement in it"""
    os.makedirs(output, exist_ok=True)
    source = shutil.copy(os.path.join(HERE, "EternalAoCheck.cpp"), output)
    if replaced:  # Next to the source, so before the game's
        Occlusion.write(os.path.join(output, "AmbientOcclusion.hpp"), Occlusion.replace_all(Occlusion.read(Eternal.HEADER), replaced, text))
    built, printed = Native.run(output, [source], game="DOOM Eternal")
    return (None if built is None else os.path.join(output, "EternalAoCheck.exe")), printed


SHADER_MUTATIONS = {
    "the encoded direction's length with another exponent": ("1.0 / 0.7)", "1.0 / 0.8)"),
    "no occlusion as a little of it": ("normal) > 0.0 ? 1.0 : -1.0", "normal) > 0.0 ? -1.0 : 1.0"),
    "the view's z the other way in the encoding": ("direction.z = -direction.z;", ""),
    "the normal alone": (" + tangent * turn.x + bitangent * turn.y", ""),
    "a turn of any size": ("turn *= saturate(center / max(length(turn), 1e-6));", ""),
    "as black as XeGTAO goes": ("max(visibility, MinVisibility)", "saturate(visibility)"),
    "no occlusion as 0.5, which 8 bits don't have": ("float4(0.5 - (ToWorld(normal) > 0.0 ? 1.0 : -1.0) * exp2(-12.0), 1.0)", "float4(0.5, 0.5, 0.5, 1.0)"),
    "no occlusion a tenth of a step behind the surface": ("exp2(-12.0)", "5e-5"),
    "the gun by its depth alone": ("isGun = isGun && Source1.Load(tap).x == 0.0;", ""),
    "the motion in the scene's UV": (".xy * VelocityScale :", ".xy * 1.0 :"),
    "the first pixel of the four as all of them": ("isMoving && Source2.Load(tap).x < 1.0", "isMoving && Source2.Load(int3(min(id.xy * 2, SceneSize - 1), 0)).x < 1.0"),
    "the last column's slope as it is": ("      pixel -= axis;\n", ""),
    "the gun as the world": ("isGun ? viewDepth * GunScale : viewDepth", "viewDepth"),
    "the world as the gun": ("isGun = isGun && Source1.Load(tap).x == 0.0;", "isGun = Source1.Load(tap).x == 1.0;"),
    "the sky as a surface": ("depth > 0.0 ? float4", "depth >= 0.0 ? float4", "saturate((MaxDistance - viewDepth) / 5.0)", "1.0"),
    "no fade at the distance": ("/ 5.0)", "/ 0.05)"),
    "the depth unclamped": ("return saturate(Source0.Load(int3(clamp(pixel, 0, int2(Size) - 1), 0)).x);", "return Source0.Load(int3(clamp(pixel, 0, int2(Size) - 1), 0)).x;"),
    "the motion the other way": ("? -Source2.Load", "? Source2.Load"),
    "everything as moving with the camera": ("isMoving = isMoving && Source2.Load(tap).x < 1.0;", "isMoving = false;"),
    "the normals the other way": ("float4(-normal /", "float4(normal /"),
    "the slope of one side": ("sqr(afterBend) + tiny", "1.0", "sqr(beforeBend) + tiny", "0.0"),
}
NVIDIA_MUTATIONS = {"no occlusion a tenth of a step behind the surface"}  # Its rounding to 8 bits alone is that coarse
HEADER_MUTATIONS = {
    "the half depth's binding": ("AO_HALF_DEPTH = {0, 2}", "AO_HALF_DEPTH = {0, 4}"),
    "the velocity's binding": ("AO_FILLED_VELOCITY = {1, 1}", "AO_FILLED_VELOCITY = {1, 2}"),
    "the last field of view as this one": (".previous_ndc_to_view_mul = last->ndc_to_view_mul", ".previous_ndc_to_view_mul = frame.ndc_to_view_mul"),
    "half the gun's radius": (".gun_radius = 1.f, .power = 1.1f", ".gun_radius = 0.5f, .power = 1.1f"),
    "the gun's depths without their bias": ("constants.weapon_depth_end + constants.weapon_depth_bias", "constants.weapon_depth_end"),
    "the last view's origin the other way": ("offset += get(last, i, row) * (double(frame.inverse_view_matrix[i].w) - last.inverse_view_matrix[i].w);", "offset -= get(last, i, row) * (double(frame.inverse_view_matrix[i].w) - last.inverse_view_matrix[i].w);"),
    "the view to previous transposed": ("float(get(last, 0, row) * get(frame, 0, column)", "float(get(last, 0, column) * get(frame, 0, row)"),
    "the origins in floats": ("(double(frame.inverse_view_matrix[i].w) - last.inverse_view_matrix[i].w);", "double(float(float(get(last, i, row)) * frame.inverse_view_matrix[i].w) - float(float(get(last, i, row)) * last.inverse_view_matrix[i].w)) / get(last, i, row);"),
    "an odd size as an even one": ("covered = {float(size.x * 2) / float(scene_size.x), float(size.y * 2) / float(scene_size.y)}", "covered = {1.f, scene_size.y ? 1.f : 0.f}"),
    "the same noise in each frame": ("      noise_index++;\n", ""),
    "a history that always restarts": ("frame.index - last->index <= AO_MAX_FRAME_GAP", "frame.index == last->index"),
    "the last size as this one": (".previous_size = {last->size.x, last->size.y}", ".previous_size = {frame.size.x, frame.size.y}"),
    "the velocity unused": ("if (has_velocity)\n", "if (has_velocity && size.x == 0)\n"),
    "half the radius": (".radius = 6.f", ".radius = 3.f"),
    "a power of 1.5": (".power = 1.1f}", ".power = 1.5f}"),
    "no occlusion on the gun": ("near_radius = tuning.gun_radius", "near_radius = 0.01f * tuning.gun_radius"),
    "a history that goes on with the other method": ("last->method == frame.method && ", ""),
    "XeGTAO for both": ("is_gtvbao ? XeGTAO::Mode::GTVBAO : XeGTAO::Mode::XeGTAO", "XeGTAO::Mode::XeGTAO"),
}
GTVBAO_MUTATIONS = {
    "half of GT-VBAO's radius": (".radius = 3.f", ".radius = 1.5f"),
    "GT-VBAO's power of 0.8": (".power = 0.6f", ".power = 0.8f"),
    "GT-VBAO's thickness of 0.5": (".thickness = 0.15f", ".thickness = 0.5f"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder")
    parser.add_argument("named")
    parser.add_argument("--gpu", choices=GPUS, action="append")
    parser.add_argument("--mutations", nargs="?", const="1/1")
    parser.add_argument("--quiet", action="store_true", help="only what fails")
    options = parser.parse_args()
    np.seterr(all="ignore")  # The sky is at infinity
    start = time.time()

    with tempfile.TemporaryDirectory() as output, concurrent.futures.ThreadPoolExecutor() as pool:
        def draw(shaders, program, gpu, method=Eternal.METHODS[0]):
            folder = tempfile.mkdtemp(dir=output)
            try:
                return Run(folder, shaders, game, program, gpu, method, runner).execute()
            except AssertionError as problem:  # No such card, a validation error, a frame that the header refuses
                return [f"FAIL {gpu}, {method}: didn't run: {str(problem)[-600:]}"]
            finally:
                shutil.rmtree(folder)

        program = pool.submit(build, os.path.join(output, "code"))
        runner_build = pool.submit(Native.run, output, [os.path.join(HERE, "..", "DoomAoCheck", "GpuRun.cpp")], game="DOOM Eternal")
        shaders, _ = Eternal.compile_shaders(output), Eternal.compile_shaders(output, 1)
        game = Eternal.prepare_game(options.folder, output)
        (program, printed), (built, runner_printed) = program.result(), runner_build.result()
        if not program or built is None:
            print(f"FAIL EternalAoCheck.cpp and GpuRun.cpp build without warnings: {printed if not program else runner_printed}")
            return 1
        runner = os.path.join(output, "GpuRun.exe")
        lines = ["ok   the shaders compile without warnings, for Publishing and Development", *check_kernel(), *check_native(program, options.named)]
        built_in = time.time() - start
        share, shares = map(int, (options.mutations or "1/1").split("/"))
        for drawn in [pool.submit(draw, shaders, program, gpu, method) for gpu in options.gpu or GPUS for method in Eternal.METHODS if shares == 1]:
            lines += drawn.result()
        failures = sum(line.startswith("FAIL") for line in lines)
        print("\n".join(line for line in lines if not options.quiet or line.startswith("FAIL")))
        print(f"{len(lines)} checks, {failures} failures, {time.time() - start:.1f} s, {built_in:.1f} s of them to build")
        if options.mutations and not failures:
            card = (options.gpu or GPUS)[0]

            def report(text, lines, problem=""):
                caught = [line for line in lines if line.startswith("FAIL")]
                print(f"{'ok  ' if caught else 'FAIL'} mutation, {text}: {len(caught)} checks fail{', first: ' + caught[0][5:] if caught else problem}", flush=True)
                return not caught

            def draw_shader(text, replaced):
                folder = tempfile.mkdtemp(dir=output)
                source = os.path.join(folder, "Luma_DoomEternal_AO.hlsl")
                Occlusion.write(source, Occlusion.replace_all(Occlusion.read(Eternal.SHADER), replaced, text))
                return draw(shaders | Eternal.compile_shaders(folder, names=("inputs_cs", "encode_cs"), source=source), program, card), ""

            def draw_header(text, replaced, method=Eternal.METHODS[0]):
                mutated, printed = build(tempfile.mkdtemp(dir=output), replaced, text)
                if not mutated:
                    return [], " because it doesn't build: " + printed[-500:]
                found = check_native(mutated, options.named)
                return found if any(line.startswith("FAIL") for line in found) else draw(shaders, mutated, card, method), ""

            # A few at a time: each holds its images on the card
            with concurrent.futures.ThreadPoolExecutor(6 if shares == 1 else 2) as few:
                bugs = [(draw_shader, text, replaced) for text, replaced in SHADER_MUTATIONS.items() if card == "nvidia" or text not in NVIDIA_MUTATIONS]
                bugs += [(draw_header, text, replaced) for text, replaced in HEADER_MUTATIONS.items()]
                bugs += [(draw_header, text, replaced, "GTVBAO") for text, replaced in GTVBAO_MUTATIONS.items()]
                for text, job in [(bug[1], few.submit(*bug)) for bug in bugs[share - 1::shares]]:
                    failures += report(text, *job.result())
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
