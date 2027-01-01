"""DOOM Eternal: RayPatch.hpp, what Luma adds to the rays of the reflections, on the CPU. No game and no GPU.

    python Check.py <folder of the game's SPIR-V, "spv" with "spv_named" next to it> [--mutations]

RayPatchCheck.cpp patches the four ray generation shaders, as they are and after Core's upgrade of their images. Here the validator looks at them, and they run from
start to end (DoomToneCheck's Spirv.py) with made up images, constants and hits: without a mark against the game's own bit by bit, with each set of marks against the
same or a reference in doubles. --mutations: faults put into the patch on purpose, each of which has to fail. VULKAN_SDK: for the SPIR-V tools. Needs Visual Studio."""
import argparse
import collections
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Native  # noqa: E402
import Spirv  # noqa: E402

F32, F64, U32 = np.float32, np.float64, np.uint32
HEADER = os.path.join(Native.LUMA2, "Source", "Games", "DOOM Eternal", "RayPatch.hpp")
FULL, SCALED = ("54908FAA", "CB919A93"), ("83FC0F99", "AF98A630")
KINDS = {"rays": None, "core-rays": "core"}  # A patched module's and that of the one it was made from, else the game's
TARGET = "vulkan1.1spv1.4"
JITTER, OFFSET, DISTANCE = 1, 2, 8
CHANGES = 16  # Sets of bits, of which 4 has no change
STEP = 1 / 4096
MISS = F32(1e30)
OPAQUE, BLENDED, WATER = 1, 2, 3
VIEW, COMPOSITE, MASK, SCALED_COLOR = 0, 24, 26, 28
results = []


def check(name, passed, detail=""):
    results.append((bool(passed), name, detail))


def tool(name, *arguments):
    return subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", name + ".exe"), *arguments], capture_output=True, text=True)


# ---- The shaders ----

class RayShader(Spirv.Shader):
    """A ray generation shader of one function. `traces`: what it gave to each ray. `hits`: what the rays write to their payloads."""

    def _add(self, op, w):
        if op == 5341:  # An acceleration structure: nothing looks at it
            self.types[w[0]] = 26, ()
        else:
            super()._add(op, w)

    def __init__(self, path):
        super().__init__(path)
        for variable, (pointer, storage) in self.variables.items():
            if storage == 5338:  # The payloads, as outputs at their locations
                self.variables[variable] = pointer, 3

    def trace(self, count, view, textures, position, hits, per_pixel):
        """`per_pixel`: values of the view's constants for each pixel, by their offset"""
        self.traces, self.hits, self.per_pixel = [], hits, per_pixel
        buffers = collections.defaultdict(lambda: bytes(1 << 16)) | {VIEW: view}
        buffers = collections.defaultdict(lambda: bytes(1 << 16), buffers)
        self.view = view
        return self.run(count, buffers, textures, position)

    def _read(self, data, type_id, offset):
        if data is self.view and np.ndim(offset) == 0 and offset in self.per_pixel and self.types[type_id][0] == 22:
            return self.per_pixel[offset]
        return super()._read(data, type_id, offset)

    def _execute(self, op, w, values, memory, pointers, incoming, mask, count):
        if op == 4445:
            memory[w[10]] = [new if new is not None else old for new, old in zip(self.hits[len(self.traces)], memory[w[10]])]
            self.traces.append({name: values[w[i]] for name, i in (("cull", 2), ("origin", 6), ("direction", 8), ("end", 9))})
            return None
        if op == 12 and w[3] == 71:
            incident, normal = values[w[4]], values[w[5]]
            twice = 2 * Spirv._dot(normal, incident)
            values[w[1]] = [i - twice * n for i, n in zip(incident, normal)]
            return None
        if op == 12 and w[3] == 58:
            halves = [np.asarray(c, np.float16).view(np.uint16).astype(U32) for c in values[w[4]]]
            values[w[1]] = halves[0] | halves[1] << U32(16)
            return None
        if op == 12 and w[3] == 62:
            values[w[1]] = [np.asarray(values[w[4]] >> U32(shift) & U32(0xFFFF)).astype(np.uint16).view(np.float16).astype(F32) for shift in (0, 16)]
            return None
        return super()._execute(op, w, values, memory, pointers, incoming, mask, count)


def get_members(path):
    """The offsets of the view's constants, by their names"""
    shader = RayShader(path)
    block = next(struct for (struct, _), name in shader.member_names.items() if name == "raytracingtexturelodbias")
    return {name: shader.offsets[block, i] for (struct, i), name in shader.member_names.items() if struct == block}


# ---- What they see ----

class Scene:
    """count pixels in a row of images. Made up from a seed, or with the parts given."""
    WIDTH = 256

    def __init__(self, members, height=128, seed=1, **parts):
        random = np.random.default_rng(seed)
        width, count = self.WIDTH, self.WIDTH * height
        self.members, self.count, self.height = members, count, height
        uniform = lambda low, high, *shape: random.uniform(low, high, (count, *shape)).astype(F32)
        normals = random.normal(size=(count, 3))
        self.view_depth = np.exp(uniform(np.log(0.3), np.log(300)))
        self.smoothness = np.where(random.random(count) < 0.1, F32(1), uniform(0, 1))
        self.type = random.choice([OPAQUE, OPAQUE, BLENDED, WATER], count)
        self.hit = np.where(random.random(count) < 0.2, MISS, np.exp(uniform(np.log(1e-3), np.log(2e5))))
        y, x = np.divmod(np.arange(count), width)
        self.pixel = [x.astype(U32), y.astype(U32), U32(0)]
        self.view = {"projectionmatrixz": [0, 0, -1.00001, -0.0600004], "reflectionscompositemapresolution_x": width, "reflectionscompositemapresolution_y": height, "waterhalfreswidthscale": 1,
                     "ssrparms": [0, 0, 0.1, 0], "subpixeloffset": [0.31 / width, -0.77 / height, 0.1, 0.2], "upsamplersubpixeloffset_x": -0.45 / width, "upsamplersubpixeloffset_y": 0.63 / height,
                     "reflectionstemporalupscale": 1, "znearfar": [0.06, 1000, 0, 0]}
        self.view |= {f"globalvieworigin_{a}": v for a, v in zip("xyz", (12.5, -7.25, 1.75))}
        self.view |= {f"frustumvectl_{a}": v for a, v in zip("xyz", (1, 1.4, 0.8))} | {f"frustumvecdirx_{a}": v for a, v in zip("xyz", (0.1, -2.8, 0))} | {f"frustumvecdiry_{a}": v for a, v in zip("xyz", (0, 0.05, -1.6))}
        self.colors = [random.integers(1 << 32, size=count, dtype=U32) for _ in range(2)]
        self.colors = [(c & U32(0xFFFFFF00)) | U32(120) + c % U32(20) for c in self.colors]  # Of RGBE8: neither tiny nor huge
        self.transmission = np.stack([uniform(0.1, 1), uniform(0, 1)], -1)
        self.under = uniform(0, 1, 3)
        self.mask = uniform(0, 0.3)
        # Hard ones: along the axes, seen from the side, and from behind. The random ones are from behind in half of the cases.
        self.uv = np.stack([(x + 0.5) / width, (y + 0.5) / height], -1)
        to_camera = -self.get_ray(self.uv)
        sides = np.cross(to_camera, normals)
        kind = random.integers(10, size=count)
        for i, axis in enumerate(((0, 0, 1), (0, 0, -1), (1, 0, 0), (0, -1, 0))):
            normals[kind == i] = axis
        normals[kind == 4] = (sides / np.linalg.norm(sides, axis=-1, keepdims=True) + 1e-3 * random.normal(size=(count, 1)) * to_camera)[kind == 4]
        self.normal = normals
        for name, value in parts.items():
            setattr(self, name, value(self) if callable(value) else value)
        # As the normals' image has them, (octahedral, not a range from 0 to 1), then as the shader reads them
        n = self.normal / np.abs(self.normal).sum(-1, keepdims=True)
        folded = (1 - np.abs(n[:, 1::-1])) * np.where(n[:, :2] >= 0, 1, -1)
        self.octahedral = np.where(n[:, 2:] >= 0, n[:, :2], folded).astype(F32)
        xy = self.octahedral.astype(F64)
        z = 1 - np.abs(xy).sum(-1)
        xy = np.where(z[:, None] >= 0, xy, (1 - np.abs(xy[:, ::-1])) * np.where(xy >= 0, 1, -1))
        n = np.concatenate([xy, z[:, None]], -1)
        self.normal = n / np.linalg.norm(n, axis=-1, keepdims=True)
        self.coded = (1 + np.sqrt(self.smoothness.astype(F64))).astype(F32) / 2
        self.smoothness = np.where(self.coded > 0.5, (self.coded.astype(F64) * 2 - 1) ** 2, 0)

    def get_ray(self, uv):
        """To the pixel, 1 deep"""
        corner, right, down = ([self.view[f"frustumvec{part}_{a}"] for a in "xyz"] for part in ("tl", "dirx", "diry"))
        return np.asarray(corner) + np.asarray(right) * uv[:, :1] + np.asarray(down) * uv[:, 1:]

    def run(self, shader, bias=0.0, **view):
        """What it gave to the rays and wrote, as float32. `bias`: for all or for each pixel."""
        data = bytearray(4096)
        for name, value in (self.view | view).items():
            offset = self.members[name]
            data[offset:offset + 4 * np.size(value)] = np.asarray(value, F32).tobytes()
        image = lambda texels: Spirv.Texture(np.concatenate([texels, np.zeros((self.count, 4 - texels.shape[1]), F32)], 1).reshape(self.height, self.WIDTH, 4))
        depth = image((F32(0.0600004) / self.view_depth - F32(1e-5)).reshape(-1, 1))
        textures = {58: image(np.stack([self.mask, self.type.astype(F32) / F32(255)], -1)), 72: depth, 5: depth, 75: depth, 7: image(np.concatenate([np.full((self.count, 3), F32(0.5)), self.coded[:, None]], -1)),
                    8: image(self.octahedral), 56: image((self.pixel[0] % 2).astype(F32)[:, None]), 57: image(self.under)}
        packed = self.transmission.astype(np.float16).view(np.uint16).astype(U32)
        hits = [self.colors[0], self.hit, None], [self.colors[1], packed[:, 0] | packed[:, 1] << U32(16)]
        written = shader.trace(self.count, bytes(data), textures, self.pixel, hits, {self.members["raytracingtexturelodbias"]: np.broadcast_to(np.asarray(bias, F32), (self.count,))})
        stack = lambda value: np.stack([np.broadcast_to(np.asarray(c, F32), (self.count,)) for c in (value if isinstance(value, list) else [value])], -1)
        found = {f"{name} {i}": stack(value) for i, ray in enumerate(shader.traces) for name, value in ray.items()}
        return found | {key[1]: value for key, value in written.items() if isinstance(key, tuple)}


# ---- Checks ----

def check_changes(name, shader, base, members, marks, has_distance):
    """Each set of marks on 32768 random pixels"""
    scene = Scene(members)
    jitter = {"subpixeloffset": [-scene.view["subpixeloffset"][0], *scene.view["subpixeloffset"][1:]]} if has_distance else {"upsamplersubpixeloffset_x": -scene.view["upsamplersubpixeloffset_x"]}
    plain, turned = scene.run(base), scene.run(base, **jitter)
    same = lambda a, b: np.array_equal(a.view(U32), b.view(U32))
    drawn = plain["direction 0"].any(-1)  # Not where the screen space reflections are enough, or too rough
    image = COMPOSITE if has_distance else SCALED_COLOR
    assert np.isfinite(plain["direction 0"][drawn]).all() and drawn.mean() > 0.5 and not same(plain["origin 0"], turned["origin 0"])

    # The player's own values, and what is close to a mark, on different pixels
    players = np.array([0, -0.33, -5, 0.5, 1, -0.0625, 2.7, -1.03125, 0.001, -0.002, 100.3, CHANGES * STEP, 255 * STEP, 1 - 9 * STEP, -8 * STEP, (CHANGES - 256) * STEP, 0.5 * STEP, 3.02 * STEP, 1e9, -1e9, np.inf, np.nan], F32)
    vanilla = scene.run(shader, players[np.arange(scene.count) % len(players)])
    check(f"{name}: without a mark the game's own, bit by bit", vanilla.keys() == plain.keys() and all(same(vanilla[key], plain[key]) for key in plain))

    # Every set of marks on every bias, each on pixels of its own
    marks = marks.reshape(-1, 3)
    chosen = np.arange(scene.count) // 7 % len(marks)
    changes = marks[chosen, 1].astype(int)
    ours = scene.run(shader, marks[chosen, 2])
    is_on = lambda change: (changes & change != 0)
    pick = lambda key: np.where(is_on(JITTER)[:, None], turned[key], plain[key])
    distance = is_on(DISTANCE) & has_distance
    wrong = [key for key in plain if key not in ("origin 0", "origin 1", image) and not same(ours[key], pick(key))]
    wrong += [key for key in ("origin 0", "origin 1") if not same(ours[key][~is_on(OFFSET)], pick(key)[~is_on(OFFSET)])]
    wrong += [image] * (not same(ours[image][:, :3], pick(image)[:, :3]) or not same(ours[image][~distance], pick(image)[~distance]))
    wrong += ["second ray"] * (not same(ours["origin 0"], ours["origin 1"]) or not same(ours["direction 0"], ours["direction 1"]))
    check(f"{name}: each mark changes only what is its own, for every bias", not wrong, ", ".join(map(str, wrong)))

    # The place in doubles, from the image's uv
    offset = scene.view["subpixeloffset"][:2] if has_distance else [scene.view[f"upsamplersubpixeloffset_{a}"] for a in "xy"]
    uv = scene.uv + 0.5 * np.asarray(offset) * np.stack([np.where(is_on(JITTER), -1, 1), np.ones(scene.count)], -1)
    camera = np.array([scene.view[f"globalvieworigin_{a}"] for a in "xyz"])
    raw = (F32(0.0600004) / scene.view_depth - F32(1e-5)).astype(F32)
    depth = F64(F32(0.0600004)) / ((F32(1) - (F32(1) - raw)).astype(F64) + (F64(F32(1.00001)) - 1))
    place = camera + scene.get_ray(uv) * depth[:, None]
    lift = np.where(is_on(OFFSET), np.maximum(0.0005 * depth, 0.002), 0.001 / (F32(1) - (F32(1) - raw)).astype(F64))
    error = np.abs(ours["origin 0"] - (place + scene.normal * lift[:, None])).max(-1)[drawn]
    check(f"{name}: the rays' start: the pixel's place and what is added along the normal", (error < 1e-4 + 1e-6 * depth[drawn]).all(), f"off by {error.max() * 1000:.2f} mm")
    if not has_distance:
        return

    wanted = -np.minimum(scene.hit, F32(65504))
    alpha = ours[image][:, 3]
    chosen = distance & drawn
    check(f"{name}: the alpha is the negated length of the ray, -65504 for a miss", chosen.sum() > 2000 and np.array_equal(alpha[chosen], wanted[chosen]) and (alpha[chosen & (scene.hit == MISS)] == -65504).all() and (alpha[chosen] < 0).all(), f"{chosen.sum()} of them")
    check(f"{name}: the alpha is the game's without it", (alpha[~distance & drawn] >= 0).all())


def check_biases(name, shader, members):
    """Those that a player types: with up to 3 decimals from -16 to 16, with 4 from -1.6 to 1.6. Any mark with the offset shows on each of these pixels."""
    fill = lambda value: lambda scene: np.full(scene.count, value)
    scene = Scene(members, height=256, type=fill(OPAQUE), smoothness=fill(F32(0.9)), mask=fill(F32(0)))
    biases = np.resize(np.append(np.arange(-16000, 16001) / 1000, np.arange(-16000, 16001) / 10000), scene.count).astype(F32)
    plain, ours, marked = (scene.run(shader, bias) for bias in (0, biases, np.where(np.arange(scene.count) % 2, F32(OFFSET * STEP), F32((CHANGES - 1) * STEP))))
    is_shown = plain["direction 0"].any(-1).all() and (marked["origin 0"] != plain["origin 0"]).any(-1).all()
    check(f"{name}: no bias that a player types is a mark", is_shown and all(np.array_equal(ours[key].view(U32), plain[key].view(U32)) for key in plain))


def check_ids(files):
    """What the patch adds is all used"""
    unused = []
    for name, path in files.items():
        kind = name.partition(".")[2]
        if kind not in KINDS:
            continue
        with open(files[name.replace(kind, KINDS[kind]) if KINDS[kind] else name.partition(".")[0]], "rb") as file:
            bound = int.from_bytes(file.read(16)[12:], "little")
        uses = collections.Counter(int(number) for number in re.findall(r"%(\d+)", tool("spirv-dis", "--raw-id", "--no-header", path).stdout))
        added = [number for number in uses if number >= bound]
        unused += [f"{name}: %{number}" for number in added if uses[number] < 2] + [f"{name}: nothing added"] * (not added)
    check("everything that the patches add is used", not unused, ", ".join(unused[:5]))


def run_all(shaders, header):
    names = os.path.join(shaders, "..", "spv_named")
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as output, concurrent.futures.ThreadPoolExecutor(8) as pool:
        # Next to its source, a header comes before the game's
        source = os.path.join(output, "RayPatchCheck.cpp")
        for path, target in ((os.path.join(HERE, "RayPatchCheck.cpp"), source), (header, os.path.join(output, "RayPatch.hpp"))):
            with open(path, encoding="utf-8") as file, open(target, "w", encoding="utf-8") as copy:
                copy.write(file.read())
        failed, printed = Native.run(output, [source, os.path.join(Native.LUMA2, "Source", "Core", "Shaders", "ShaderSpirv.cpp")], os.path.abspath(shaders), output, game="DOOM Eternal")
        print(printed, end="")
        if failed is None:
            print("FAIL RayPatchCheck.cpp doesn't build")
            return 1
        if failed not in range(100):
            print(f"FAIL RayPatchCheck.exe ended with {failed & 0xFFFFFFFF:#x}")
            return 1
        games = {name: os.path.join(shaders, name + ".rgen.spv") for name in FULL + SCALED}
        files = {name: path for name, path in games.items()} | {f"{name}.{kind}": os.path.join(output, f"{name}.{kind}.spv") for name in games for kind in ("core", *KINDS)}
        missing = [name for name, path in files.items() if not os.path.exists(path)]
        if missing:
            print("FAIL not patched:", *missing)
            return failed + 1

        def prepare(item):
            name, path = item
            validation = tool("spirv-val", "--target-env", TARGET, path)
            flat_path = os.path.join(output, name + ".flat")
            optimized = tool("spirv-opt", "--target-env=" + TARGET, "--inline-entry-points-exhaustive", "--eliminate-dead-functions", path, "-o", flat_path)
            return name, validation.stderr.strip()[:300], optimized.stderr.strip()[:300]
        prepared = list(pool.map(prepare, files.items()))
        broken = [f"{name}: {error}" for name, *errors in prepared for error in errors if error]
        check(f"the validator takes the {len(files)} modules: the game's, Core's and both patched", not broken, " | ".join(broken[:3]))
        check_ids(files)
        load = lambda name: RayShader(os.path.join(output, name + ".flat"))
        marks = np.fromfile(os.path.join(output, "marks.bin"), F32)
        unmarked = marks.reshape(-1, 3)[::CHANGES]
        assert np.array_equal(np.unique(marks.reshape(-1, 3)[:, 1]), np.arange(CHANGES))
        check("no changes: the player's own bias, else at most 1/32 from it", np.array_equal(unmarked[:, 0], unmarked[:, 2]) and all(abs(m[2] - m[1] * STEP - m[0]) <= 1 / 32 for m in marks.reshape(-1, 3).astype(F64) if m[1]))

        jobs = []
        for name in games:
            members = get_members(os.path.join(names, name + ".rgen.spv"))
            for kind, base in KINDS.items():
                jobs.append(pool.submit(check_changes, f"{name}.{kind}", load(f"{name}.{kind}"), load(f"{name}.{base}" if base else name), members, marks, name in FULL))
            jobs.append(pool.submit(check_biases, name, load(name + ".core-rays"), members))
        for job in jobs:
            job.result()
    for passed, name, detail in sorted(results, key=lambda result: result[1]):
        print("ok  " if passed else "FAIL", name + (f" ({detail})" if detail else ""))
    return failed + sum(not passed for passed, *_ in results)


# What to change in RayPatch.hpp: (name, code, code in its place)
MUTATIONS = (
    ("the jitter keeps its sign", "patch.Add(OP_F_NEGATE, module->float_type, {jitter_x})", "jitter_x"),
    ("the distance isn't negated", "length = patch.Add(OP_F_NEGATE, module->float_type, {patch.Extended(module->float_type, FMIN, {hit, longest})})", "length = patch.Extended(module->float_type, FMIN, {hit, longest})"),
    ("the distance isn't limited", "FMIN, {hit, longest}", "FMIN, {hit, longest == 0 ? longest : hit}"),
    ("the distance with the offset", "patch.AddUint(RAY_CHANGE_DISTANCE)", "patch.AddUint(RAY_CHANGE_OFFSET)"),
    ("the distance with the bit that has no change", "patch.AddUint(RAY_CHANGE_DISTANCE)", "patch.AddUint(RAY_CHANGE_DISTANCE | 4)"),
    ("the distance with any change", "patch.Select(test(distance_bit), length,", "patch.Select(distance_bit == 0 ? distance_bit : is_mark, length,"),
    ("a constant that only the full size shaders need in all of them", "longest = places ? patch.AddFloat(RAY_LONGEST) : 0", "longest = patch.AddFloat(RAY_LONGEST)"),
    ("marks end before the distance's", "changes_end = patch.AddUint(RAY_CHANGES_END)", "changes_end = patch.AddUint(8)"),
    ("the tolerance of a typed bias", "RAY_MARK_TOLERANCE = 1.f / 256.f", "RAY_MARK_TOLERANCE = 1.f / 64.f"),
    ("the largest offset, not the smallest", "FMAX, {patch.Float(OP_F_MUL, position->operands[4]", "FMIN, {patch.Float(OP_F_MUL, position->operands[4]"),
    ("any fraction is a mark", "RAY_MARK_TOLERANCE = 1.f / 256.f", "RAY_MARK_TOLERANCE = 1.f"),
    ("the marks have no end", "patch.Bool(OP_U_LESS_THAN, bits, changes_end)", "patch.Bool(OP_U_LESS_THAN, no_bits, changes_end)"),
)


def check_mutations(shaders):
    with open(HEADER, encoding="utf-8") as file:
        text = file.read()

    def run(mutation):
        name, old, new = mutation
        assert text.count(old) == 1, name
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
            header = os.path.join(folder, "RayPatch.hpp")
            with open(header, "w", encoding="utf-8") as file:
                file.write(text.replace(old, new))
            printed = subprocess.run([sys.executable, os.path.abspath(__file__), shaders, "--header", header], capture_output=True, text=True)
        failures = [line for line in printed.stdout.splitlines() if line.startswith("FAIL")]
        return name, failures or [printed.stderr[-300:]] if printed.returncode else [], "doesn't build" in printed.stdout or not failures
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        caught = list(pool.map(run, MUTATIONS))
    for name, failures, is_other in caught:
        print("ok  " if failures and not is_other else "FAIL", f"caught: {name} ({len(failures)} failed, {failures[0][5:120] if failures else 'none'})")
    return sum(not failures or is_other for _, failures, is_other in caught)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("shaders")
    parser.add_argument("--header", default=HEADER, help="another RayPatch.hpp")
    parser.add_argument("--mutations", action="store_true")
    arguments = parser.parse_args()
    failures = run_all(arguments.shaders, arguments.header)
    if arguments.mutations:
        failures += check_mutations(arguments.shaders)
    print(f"{failures} failed")
    return failures != 0


if __name__ == "__main__":
    sys.exit(main())
