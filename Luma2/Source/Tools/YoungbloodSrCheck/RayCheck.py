"""Wolfenstein: Youngblood: what RayJitterPatch.hpp's noise and GlassPatch.hpp add to the game's shaders, run on the CPU (see ../DoomToneCheck/Spirv.py). The
noise also as rays through the composite's blur, against the game's. No game and no GPU.

    python RayCheck.py <folder of the game's "<hash>.<stage>.spv"> <folder of what ShaderCheck.exe wrote>

VULKAN_SDK: for dxc and the SPIR-V tools."""
import argparse
import concurrent.futures
import os
import sys
import tempfile

import numpy as np

import GuideCheck
import Spirv
from GuideCheck import check

F32, U32 = np.float32, np.uint32
STEP = 1 / 4096  # Of the marks
NOISE, GLASS = 64, 128
RAYS, GLASS_RAYS = "A36503BF", "AFCFDDD3"
VIEW_ROW = 19  # Of the blur's radius


class Added(Spirv.Shader):
    """The instructions that a patch added to a module, in their order, for given values of the game's"""

    def __init__(self, original, patched):
        super().__init__(patched)
        with open(original, "rb") as file:
            self.first = int.from_bytes(file.read(16)[12:], "little")  # The game's ids are below it
        self.definitions = {w[1]: (op, w) for _, block in self.blocks for op, w in block if len(w) > 1 and w[0] in self.types}  # By id
        self.code = [(op, w) for _, block in self.blocks for op, w in block if len(w) > 1 and w[0] in self.types and w[1] >= self.first]

    def used(self):
        """The game's ids that it reads, but for constants"""
        operands = {12: slice(4, None), 81: slice(2, 3), 65: slice(2, 3), 95: slice(2, 4)}
        found = [i for op, w in self.code for i in w[operands.get(op, slice(2, None))] if i < self.first and i not in self.constants]
        return list(dict.fromkeys(found))

    def evaluate(self, count, given, radius):
        """`given`: values by id, the view's constants get the blur's radius"""
        values = self.constants | given
        view = next((w[2] for op, w in self.code if op == 65), None)
        pointers = {}
        if view:
            data = bytearray(8192)
            block = self.types[self.variables[view][0]][1][1]
            offset = self.offsets[block, VIEW_ROW] + 4
            data[offset:offset + 4] = F32(radius).tobytes()
            pointers[view] = bytes(data), block, 0
        mask = np.ones(count, bool)
        with np.errstate(all="ignore"):
            for op, w in self.code:
                if op == 12 and w[3] == 58:
                    halves = [np.asarray(c, np.float16).view(np.uint16).astype(U32) for c in np.broadcast_arrays(*values[w[4]])]
                    values[w[1]] = halves[0] | halves[1] << U32(16)
                elif op == 12 and w[3] == 62:
                    values[w[1]] = [np.asarray(values[w[4]] >> U32(shift) & U32(0xFFFF)).astype(np.uint16).view(np.float16).astype(F32) for shift in (0, 16)]
                else:
                    self._execute(op, w, values, {}, pointers, [], mask, count)
        return values[self.code[-1][1][1]]


# ---- The random numbers ----

def white(x, y, frame):
    """The game's"""
    m = np.uint64(0xFFFFFFFF)
    a, b = ((y & 511) * 512 + (x & 511)).astype(np.uint64), np.full(x.shape, frame, np.uint64)
    total = 0
    mix = lambda v, first, second: (((v << np.uint64(4)) + np.uint64(first)) ^ (v + np.uint64(total)) ^ ((v >> np.uint64(5)) + np.uint64(second))) & m
    for _ in range(16):
        total = (total + 0x9E3779B9) & 0xFFFFFFFF
        a = (a + mix(b, 0xA341316C, 0xC8013EA4)) & m
        b = (b + mix(a, 0xAD90777D, 0x7E95761E)) & m
    return [(v & np.uint64(0xFFFFFF)).astype(F32) / F32(1 << 24) for v in (a, b)]


def get_curve(order):
    """The Hilbert curve's index of each pixel, y first, built from 4 smaller ones"""
    curve = np.zeros((1, 1), np.int64)
    for _ in range(order):
        n = curve.size
        # The first quarter is turned, the last one the other way
        curve = np.block([[curve.T, 3 * n + curve[::-1, ::-1].T], [n + curve, 2 * n + curve]])
    return curve


def check_noise(shaders, patched):
    noise = Added(os.path.join(shaders, RAYS + ".5313.spv"), os.path.join(patched, RAYS + ".noise.spv"))
    _, _, frame_id, _, random_id = noise.used()
    # "y * 512 + x" of the game's, each from its component of the pixel
    code = noise.definitions
    y_id, row = next((w[2], w[1]) for op, w in code.values() if op == 132 and noise.constants.get(w[3]) == 512)
    x_id = next(w[3] for op, w in code.values() if op == 128 and w[2] == row)
    assert [int(noise.constants[code[code[i][1][2]][1][3]]) for i in (x_id, y_id)] == [0, 1]
    y, x = (axis.ravel() for axis in np.meshgrid(np.arange(1080), np.arange(1920), indexing="ij"))
    game = white(x, y, 5)

    def run(x, y, frame, radius=50 + NOISE * STEP, game=(F32(0), F32(0))):
        return noise.evaluate(len(x), {x_id: (x & 511).astype(U32), y_id: (y & 511).astype(U32), frame_id: U32(frame), random_id: list(game)}, radius)
    same = all(np.array_equal(ours, theirs) for radius in (50, 50.1, 50 + (255 - NOISE) * STEP, 50.5) for ours, theirs in zip(run(x, y, 5, radius, game), game))
    check("the random numbers without their mark: the game's", same)
    # Written again: the curve by its definition, the sequence in doubles
    curve = get_curve(6)
    steps = np.abs(np.diff(np.stack(np.unravel_index(np.argsort(curve.ravel()), curve.shape)))).sum(0)
    assert (steps == 1).all(), "not a curve"
    worst = 0
    for frame in (0, 1, 63, 64, 1000003):
        index = curve[y % 64, x % 64] + 288 * (frame % 64)
        ours = run(x, y, frame)
        for number, factor in zip(ours, (0.7548776662466927, 0.5698402909980532)):
            difference = np.abs(number - (0.5 + index * factor) % 1)
            worst = max(worst, np.minimum(difference, 1 - difference).max())
        assert all((number >= 0).all() and (number < 1).all() for number in ours)
    check("with it: R2 along a Hilbert curve, from 0 to below 1", worst < 1e-4, f"off by {worst:.1e}")
    # Each number alone, sorted against even steps: over a tile, and over 64 frames of 256 pixels
    tile = (x < 64) & (y < 64)

    def get_unevenness(get):
        over_tile = max(np.abs(np.sort(number) - (np.arange(4096) + 0.5) / 4096).max() for number in get(x[tile], y[tile], 7))
        pixels = np.stack([get(np.arange(256), np.full(256, 9), frame) for frame in range(64)])
        return over_tile, np.abs(np.sort(pixels, 0) - ((np.arange(64) + 0.5) / 64)[:, None, None]).max()
    ours, theirs = get_unevenness(run), get_unevenness(white)
    check("more even than the game's over 64x64 pixels and over 64 frames of a pixel", all(a < b / 3 for a, b in zip(ours, theirs)), f"off by {ours[0]:.4f} and {ours[1]:.3f} against {theirs[0]:.4f} and {theirs[1]:.3f}")
    return run


def check_blur(shaders, run):
    """Rays from a flat rough surface to a wall of bright stripes with a lamp, through the composite"""
    size = 128
    G = GuideCheck
    G.WIDTH = G.HEIGHT = size
    G.noise.__kwdefaults__.update(height=size, width=size)
    y, x = (axis.ravel() for axis in np.meshgrid(np.arange(size), np.arange(size), indexing="ij"))
    G.COUNT, G.POSITION, G.INSTANCE = size * size, [x.astype(U32), y.astype(U32), U32(0)], [1 / size] * 4
    with tempfile.TemporaryDirectory() as output:
        G.compile_all(G.GAME, output, ["DeferredCompositeRT"], G.BUILDS[:1])
        shader = G.flatten(os.path.join(output, "DeferredCompositeRT0"), os.path.join(output, "ours"))
    _, octahedral = G.get_forward()
    view_depth, inside = 5, (x > 26) & (x < size - 26) & (y > 26) & (y < size - 26)
    fill = lambda *values: G.texture(np.broadcast_to(np.asarray(values, F32), (size, size, 4)).copy())

    def blur(color, smoothness, frame):
        compressed = np.repeat((color / (1 + 5 * color)).astype(F32).reshape(size, size, 1), 4, -1)
        compressed[..., 3] = view_depth * 0.01
        images = G.get_images() | {3: G.texture(np.full((size, size), G.get_device_depth(view_depth))), (1, 2): G.texture(compressed), (1, 3): fill(1, 1, 1, (1 + smoothness**0.5) / 2),
                                   (1, 4): fill(*octahedral, 0, 0), (1, 5): fill(0.5, 0.5, 0.5, 0.5), (1, 6): fill(0, 0, 0, 0), (1, 7): fill(0, 0, 0, 0)}
        return G.run_composite(shader, images, ssdoparms=[0, 0, 0, 0], fogparms=[0, 0, 0, 0], resolutionscale=[1, 1, 1, 1], ssrparms=[1, 0.03, 0, int(f"{frame % 16:04b}"[::-1], 2)])[:, 0].astype(np.float64)

    def trace(numbers, smoothness):
        """The color each ray finds. Seen from straight above, the game's lobe is a disk in the space of the normals."""
        alpha = (1 - smoothness) ** 4
        radius, angle = np.sqrt(np.asarray(numbers[0], np.float64) * 0.75), np.asarray(numbers[1], np.float64) * 2 * np.pi
        slope = alpha * radius / np.sqrt(1 - radius**2)
        reach = 2 * slope / np.maximum(1 - slope**2, 0.05)  # Of the mirrored ray, for each unit up
        wall_x, wall_y = x / size + reach * np.cos(angle) * 1.5, y / size + reach * np.sin(angle) * 1.5
        color = 0.03 + 0.2 * (np.floor(wall_x * 6) % 2)
        return np.where((np.abs(wall_x - 0.55) < 0.12) & (np.abs(wall_y - 0.45) < 0.1), 1.0, color)

    def get_mean(index, smoothness):
        """Of the compressed color over many rays. Each smoothness has its own part of one sequence."""
        random, count = np.random.default_rng(4), 3000
        random.bit_generator.advance(index * count * 2 * size * size)
        return np.mean([(c := trace(random.random((2, size * size)), smoothness)) / (1 + 5 * c) for _ in range(count)], 0)

    frames = range(40, 72)
    ratios = []
    kinds = 0.4, 0.55, 0.7
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        means = list(pool.map(get_mean, range(3), kinds))
    for smoothness, mean in zip(kinds, means):
        rays = lambda numbers: trace(numbers, smoothness)
        truth = np.stack([blur(mean / (1 - 5 * mean), smoothness, frame) for frame in range(16)])
        errors = []
        for numbers in (lambda frame: white(x, y, frame), lambda frame: run(x, y, frame)):
            images = np.stack([blur(rays(numbers(frame)), smoothness, frame) - truth[frame % 16] for frame in frames])
            blocks = images.reshape(-1, size, size)[:, 32:96, 32:96].reshape(-1, 16, 4, 16, 4).mean((2, 4))
            weights = 0.9 ** np.arange(len(frames))[::-1]
            errors.append([np.sqrt((images[:, inside] ** 2).mean()), np.sqrt((blocks**2).mean()), np.sqrt((np.tensordot(weights / weights.sum(), images[:, inside], 1) ** 2).mean()), images[:, inside].mean() / truth[:, inside].mean()])
        ratio = [ours / theirs for ours, theirs in zip(errors[1][:3], errors[0][:3])]
        ratios.append(ratio)
        print(f"     smoothness {smoothness}: the error is {ratio[0]:.2f} of the game's in a frame, {ratio[1]:.2f} in blocks of 4x4 pixels, {ratio[2]:.2f} after a TAA; brightness off by {errors[1][3] * 100:+.2f} %, the game's by {errors[0][3] * 100:+.2f} %")
    ratios = np.asarray(ratios)
    check("the blur of the new rays: less error than of the game's in blocks of pixels, and on average in a frame and after a TAA", (ratios[:, 1] < 1).all() and (ratios.mean(0) < 1).all())


# ---- The glass ----

def check_glass(shaders, patched):
    rays = Added(os.path.join(shaders, GLASS_RAYS + ".5313.spv"), os.path.join(patched, GLASS_RAYS + ".glass.spv"))
    random = np.random.default_rng(5)
    count = 100000
    ids = rays.used()
    names = {}  # The view, the part of the distance, the light's three, the alpha: by the order in which the patch reads them
    names["view"], names["part"], names["alpha"], names["r"], names["g"], names["b"] = ids

    def write(distance, hit, light, radius=50 + GLASS * STEP, truncates=False):
        """A layer's image: (light, alpha), 0 where there's no pane (a distance of 0) or none within 50 m"""
        half = np.float16(distance * F32(0.01))  # The pane's image. How a GPU rounds to it is its own choice.
        if truncates:
            half = np.where(half.astype(F32) > distance * F32(0.01), np.nextafter(half, np.float16(0)), half)
        stored = half.astype(F32) * F32(100)
        part = stored / F32(50)
        alpha = (np.sqrt(np.clip(1 - part, 0, 1)) * hit).astype(F32)
        light = np.where((hit > 0)[:, None], light, 0).astype(F32)
        given = {names["part"]: part, names["alpha"]: alpha, **{names[c]: light[:, i] for i, c in enumerate("rgb")}}
        texel = np.stack([np.broadcast_to(c, distance.shape) for c in rays.evaluate(len(distance), given, radius)], -1).astype(np.float16).astype(F32)
        texel[(distance == 0) | (part >= 1)] = 0
        return texel
    near = np.exp(random.uniform(np.log(0.3), np.log(49), count)).astype(F32)
    light = random.random((count, 2, 3)).astype(np.float16).astype(F32)
    hits = np.where(random.random((count, 2)) < 0.7, 1, np.where(random.random((count, 2)) < 0.6, 0, random.random((count, 2)))).astype(F32)
    plain = write(near, hits[:, 0], light[:, 0], 50)
    fade = lambda distance: np.sqrt(np.clip(1 - distance / 50, 0, 1))
    check("the glass' rays without their mark: the game's", np.allclose(plain[:, 3], fade(near) * hits[:, 0], atol=2e-3) and (plain[:, 3] >= 0).all())

    for name in ("EC4CC827", "BC6BF50C"):
        pane = Added(os.path.join(shaders, name + ".ps.spv"), os.path.join(patched, name + ".panes.spv"))
        pixel, first, second, distance_id, game = pane.used()
        code = pane.definitions
        position = code[code[pixel][1][2]][1][2]
        assert code[pixel][0] == 79 and code[pixel][1][4:] == (0, 1) and pane.decorations[position][11] == 15, "not the pixel"

        def show(distance, layers):
            """What a pane at the distance adds and how much of it, (light, part)"""
            rows, width = 100, len(distance) // 100
            images = [Spirv.Texture(layer.reshape(rows, width, 4)) for layer in layers]
            given = {pixel: [np.arange(len(distance)) % width + F32(0.5), np.arange(len(distance)) // width + F32(0.5)], first: images[0], second: images[1], distance_id: distance, game: [(layers[0] + layers[1])[:, i] for i in range(4)]}
            result = np.stack([np.broadcast_to(c, distance.shape) for c in pane.evaluate(len(distance), given, 0)], -1)
            return result[:, :3], np.minimum(result[:, 3], 1)
        nothing = np.zeros((count, 4), F32)
        both = show(near, (plain, write(near * F32(1.1), hits[:, 1], light[:, 1], 50)))
        check(f"{name}: without the rays' mark the game's sum", np.array_equal(both[0], plain[:, :3] + write(near * F32(1.1), hits[:, 1], light[:, 1], 50)[:, :3]))
        wanted = [np.where((hits[:, i] > 0)[:, None], light[:, i], 0) for i in range(2)]
        off = lambda shown, distance, i: np.abs(shown[1] - fade(distance) * hits[:, i]).max(), lambda shown, i: np.abs(shown[0] - wanted[i])[shown[1] > 0].max()
        alone = write(near, hits[:, 0], light[:, 0])
        errors = [max(off[0](shown, near, 0), off[1](shown, 0)) for shown in (show(near, (alone, nothing)), show(near, (nothing, alone)))]
        check(f"{name}: one pane in either layer: its own light, as much of it as in the game", max(errors) < 0.08, f"off by {max(errors):.3f}")
        truncated = show(near, (write(near, hits[:, 0], light[:, 0], truncates=True), nothing))
        check(f"{name}: also from a GPU that rounds down", max(off[0](truncated, near, 0), off[1](truncated, 0)) < 0.08)
        # Far enough apart for the steps and the half floats
        gap = 0.03 + 0.1 * np.sqrt(near / 50)
        far = np.minimum(near + gap + random.exponential(1, count).astype(F32), F32(49.99))
        apart = far - near > gap - 1e-5
        layers = alone, write(far, hits[:, 1], light[:, 1])
        shown = show(near, layers), show(far, layers)
        exact = [np.abs(part - fade(distance) * hits[:, i])[apart].max() for i, ((_, part), distance) in enumerate(zip(shown, (near, far)))]
        colors = [np.abs(color - wanted[i])[apart & (part > 0)].max() for i, (color, part) in enumerate(shown)]
        check(f"{name}: two panes: each its own light, once", max(exact) < 0.08 and max(colors) == 0, f"parts off by {max(exact):.3f}")
        missed = apart & (hits[:, 0] == 0)
        check(f"{name}: a pane whose ray missed keeps its image based light, whatever the other one mirrors", missed.any() and not shown[0][1][missed].any())
        third = show(far + F32(1), layers)
        there = far < 48.9  # From 50 m on the part is 0 anyway
        check(f"{name}: a pane that is in no layer adds none of them", not third[0][there].any() and not third[1].any())
        close = write(near + F32(0.001), hits[:, 1], light[:, 1])
        shown = show(near, (alone, close))
        single = np.minimum(np.abs(shown[0] - wanted[0]).max(-1), np.abs(shown[0] - wanted[1]).max(-1))
        check(f"{name}: two panes in one place: one of the lights, not the sum", (single[shown[1] > 0] == 0).all())
    # The number: none is a NaN, infinite, or one that the game's could be. Its own panes take what is above 1 as 1.
    grid = np.linspace(0.001, 49.9, count).astype(F32)
    alphas = np.concatenate([write(grid, np.full(count, hit, F32), light[:, 0])[:, 3] for hit in (0, 0.5, 1)])
    check("the pane's number: finite and from 2 on, all of the light to a pane that isn't patched", np.isfinite(alphas).all() and (alphas >= 2).all(), f"{alphas.min():.0f} to {alphas.max():.0f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("spirv")
    parser.add_argument("patched")
    arguments = parser.parse_args()
    run = check_noise(arguments.spirv, arguments.patched)
    check_glass(arguments.spirv, arguments.patched)
    check_blur(arguments.spirv, run)
    return len(GuideCheck.failures)


if __name__ == "__main__":
    sys.exit(main())
