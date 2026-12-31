"""Wolfenstein: Youngblood: Luma's tonemap, plain and for the game's cameras, against the game's own, on the CPU (DoomToneCheck's Spirv.py).
Random images and constants. No game and no GPU.

    python Check.py <folder with the game's SPIR-V, <hash>.cs.spv> [--mutations]

--mutations: faults put into the shader on purpose, each of which has to fail. VULKAN_SDK: for dxc and the SPIR-V tools."""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Spirv  # noqa: E402

F32 = np.float32
Spirv.BINARY.setdefault(138, np.fmod)  # SRem
Spirv.BINARY.setdefault(139, np.mod)  # SMod
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "Wolfenstein Youngblood", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
SHADERS = {"Tonemap": ("DE5E2D30", "5F143164"), "TonemapCCTV": ("B70995A7", "C4CF9033")}
SETTINGS = (7, 13)
SDR, HDR = 0, 1
WIDTH, HEIGHT = 96, 64
COUNT = WIDTH * HEIGHT
GAME_WHITE = 203
PEAK_ERROR = 1.002  # The rolloff's own, of light above 1e5: its anchor is lost in the float's rounding
results = []


def check(name, passed, detail=""):
    results.append((bool(passed), name, detail))


def take_results(quiet=False):
    """Prints what was checked since the last time. Returns the names of the failures."""
    taken, results[:] = results[:], []
    if not quiet:
        print("".join(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}\n" for passed, name, detail in taken), end="")
    return [name for passed, name, _ in taken if not passed]


# ---- Shaders ----

def tool(name, *arguments, **options):
    return subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", name + ".exe"), *arguments], capture_output=True, text=True, **options)


def flatten(source, output):
    """Without functions and loops, which Spirv.py doesn't run"""
    text = tool("spirv-dis", source, check=True).stdout
    text = re.sub(r"(OpLoopMerge \S+ \S+) None", r"\1 Unroll", text)  # The optimizer only unrolls what asks for it
    tool("spirv-as", "--target-env", "vulkan1.0", "--preserve-numeric-ids", "-o", output, input=text, check=True)
    tool("spirv-opt", "-O", "--loop-unroll", "-O", "--loop-unroll", "-O", output, "-o", output, check=True)
    return Spirv.Shader(output)


def compile_ours(folder, output, builds=((0, 0), (0, 1), (1, 1))):
    """builds: DEVELOPMENT and TEST. Returns the shaders of the first."""
    defines = ["_VULKAN=1", "_D3D11=0", "_D3D12=0"] + [f"LUMA_{name}_CB_INDEX=b{slot}, space7" for name, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]
    jobs = {}
    for name, hashes in SHADERS.items():
        file = os.path.join(folder, f"{name}_{'_'.join('0x' + h for h in hashes)}.cs_5_0.hlsl")
        for development, test in builds:
            command = [os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe"), "-T", "cs_6_0", "-E", "main", "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-WX", "-I", folder, "-I", GAME, "-I", CORE]
            for define in [*defines, f"DEVELOPMENT={development}", f"TEST={test}", *["CPU_DEVELOPMENT=1"] * development]:
                command += ["-D", define]
            path = os.path.join(output, f"{name}{development}{test}")
            jobs[name, development, test] = path, subprocess.Popen([*command, file, "-Fo", path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for (name, development, test), (path, job) in jobs.items():
        messages = job.communicate()[0]
        check(f"{name}, DEVELOPMENT {development}, TEST {test}: compiles without warnings", job.returncode == 0, messages[:800])
        assert job.returncode == 0, messages[:800]
        validation = tool("spirv-val", "--target-env", "vulkan1.0", path)
        check(f"{name}, DEVELOPMENT {development}, TEST {test}: valid SPIR-V", validation.returncode == 0, validation.stderr[:400])
    first = "".join(map(str, builds[0]))
    return {name: flatten(os.path.join(output, name + first), os.path.join(output, name + "_flat")) for name in SHADERS}, {name: Spirv.Shader(os.path.join(output, name + first)) for name in SHADERS}


def check_interface(name, ours, game, game_hash):
    ours, theirs = (({key: value for key, value in shader.bindings().items() if key != SETTINGS}, shader.local_size) for shader in (ours, game))
    kind = lambda value: value[0] if isinstance(value, tuple) else value
    check(f"{name} {game_hash}: the same bindings and group size", {k: kind(v) for k, v in ours[0].items()} == {k: kind(v) for k, v in theirs[0].items()} and ours[1] == theirs[1], f"{len(ours[0])} bindings")
    for key, value in theirs[0].items():
        if kind(value) == "buffer":
            check(f"{name} {game_hash}: the same offsets in buffer {key}", ours[0].get(key) == value, f"{len(value) - 1} rows")


# ---- Inputs ----

rng = np.random.default_rng(5)
rows, columns = np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), indexing="ij")
PIXELS = [columns.ravel().astype(np.uint32), rows.ravel().astype(np.uint32), np.uint32(0)]
Texture = Spirv.Texture


def noise(highest=1.0, power=1.0, height=HEIGHT, width=WIDTH):
    return (rng.random((height, width, 4)) ** power * highest).astype(F32)


def blocks(highest):
    return np.kron(noise(highest, 3.0, HEIGHT // 8, WIDTH // 8), np.ones((8, 8, 1))).astype(F32)


def constant(*value):
    return Texture(np.full((1, 1, 4), 1.0, F32) * np.resize(np.asarray(value, F32), 4))


WRAP = (True, True)
scene = blocks(12.0)
scene[::7, ::5, :3] = 0.0
scene[3::9, 2::11, :3] = 200.0  # Not more: with every effect at once the game squares it out of a float's range and draws black
TEXTURES = {1: constant(1.3), 2: Texture(noise(), WRAP), 3: Texture((127 / 255 + (noise() - 0.5) * 0.02).astype(F32)), 4: Texture(noise()), 5: Texture(blocks(3.0)), 6: Texture(blocks(1.0)), 7: Texture(noise(height=1)), 8: Texture(noise()),
            9: Texture(noise(height=1)), 10: Texture(noise(), WRAP), 11: Texture(noise(), WRAP), (1, 1): Texture(noise(), WRAP), (1, 2): Texture(noise(), WRAP), (1, 3): Texture(scene)}


def pack(values):
    return np.asarray(values, F32).tobytes()


def hable(c, a, b, w, p, r):
    return (c * (a * c + p) + r) / (c * (a * c + b) + 0.06) - w


TEXTBOOK = (0.22, 0.3, 0.01 / 0.3, 0.03, 0.002)  # A, B, W, P, R
CAPTURED = (0.55, 0.3, 0.02667, 0.03, 0.0016)  # Of a Wolfenstein II cutscene
LONG_TOE = (0.3, 0.1, 0.002 / 0.06, 0.01, 0.002)  # Made up: its pivot is above mid gray
NO_GRADE = {18: [0, 1, 0, 5], 19: [1, 0, 0, 0], 20: [1, 0, 0, 0], 21: [0] * 4, 22: [0] * 4, 23: [1, 1, 1, 0]}


def get_constants(changes=None, scale=(1.0, 1.0), curve=TEXTBOOK):
    a, b, w, p, r = curve
    x, y = scale
    view = {0: [0, 0, 0, 0], 1: [x, y, 1 / x, 1 / y], 2: [3.7, 0, 0, 0], 3: [x, y, 1 / x, 1 / y], 4: [1, 0.9, 1, 1 / 0.9], 5: [0] * 4, 6: [0] * 4, 7: [0] * 4, 8: [0] * 4,
            9: [0.012, 1.5, 0, 1], 10: [1 / (x * WIDTH), 1 / (y * HEIGHT), 1 / WIDTH, 1 / HEIGHT], 11: [0, 0, 0.3, 1.06], 12: [0.4, 0.9, 1.5, 0.8], 13: [0.7, 1.2, 0.1, 0], 14: [1 / WIDTH, 0, 0, 0],
            15: [1, 0.3, 0.5625, 0.4], 16: [0.3, 0.02, 0.6, 1], 17: [0.02, 0.01, 0.03, 0], 18: [4, -0.1, 1, -0.6], 19: [1.1, -0.2, 0.15, 0], 20: [0.9, 0.1, -0.05, 0], 21: [0.1, 0, -0.1, 0.001],
            22: [-0.05, 0.03, 0.02, -0.002], 23: [1, 1.02, 0.97, 0.003], 24: [1, 0, 0, 0], 25: [a, b, 0.123, w], 26: [p, r, 1 / hable(11.2, *curve), 0]} | (changes or {})
    return {0: pack([view[i] for i in range(27)]), (1, 0): pack([[1 / WIDTH, 1 / HEIGHT] * 2, [WIDTH, HEIGHT, 1 / WIDTH, 1 / HEIGHT], [70345, 1678, 0, 0]])}


CASES = {
    "plain": {},
    "under water": {0: [0, 0, 1, 0.6]},
    "out of water": {0: [0, 0, -1, 0.3]},
    "near death": {5: [0.7, 0.8, 0.6, 0]},
    "suffocation": {6: [0.6, 0, 0, 0]},
    "suffocation at its end": {6: [0.95, 0, 0, 0]},
    "sprint": {6: [0, 0, 0.8, 0]},
    "simulation": {7: [0.9, 0, 0, 0]},
    "dark vision": {8: [0.6, 0, 0, 0]},
    "dark vision in full": {8: [1, 0, 0, 0]},
    "vignette": {9: [0.012, 1.5, 0.8, 1.6]},
    "vignette, a circle": {9: [0, 1, 1, 1], 12: [1, 1.1, 2, 1.3]},
    "vignette, a small square": {9: [0, 1, 0.7, 0.8], 12: [0, 2.5, 0.6, 2]},
    "gradient": {13: [0.7, 1.2, 0.1, 0.6]},
    "gradient, steep": {13: [-2.1, 9, -0.3, 1]},
    "aberration": {9: [0.05, 0.6, 0, 1]},
    "saturation 1.4 on the encoded color": {19: [1.4, 0, 0, 0], 24: [1.4, 0, 0, 0]},
    "saturation 0.5 on the encoded color": {19: [0.7, -0.2, 0.1, 0], 24: [1.01, 0, 0, 0]},
    "contrast": {11: [0, 0, 0.3, 1.3]},
    "low contrast": {11: [0, 0, 0, 0.7]},
    "late": {2: [813.456, 0, 0, 0]},  # Time
    "a view smaller than its target": {3: [0.5, 0.8, 2, 1.25]},
    "all": {0: [0, 0, 1, 0.4], 5: [0.5, 0.9, 0.9, 0], 6: [0.5, 0, 1, 0], 7: [0.5, 0, 0, 0], 8: [0.3, 0, 0, 0], 9: [0.012, 1.5, 0.8, 1.6], 13: [0.7, 1.2, 0.1, 0.6], 19: [1.4, 0, 0, 0], 24: [2, 0, 0, 0]},
}


def get_settings(shader, mode=HDR, peak=1000, white=GAME_WHITE, **changes):
    if mode == SDR:
        peak = white = 80
    values = dict(DisplayMode=mode, PeakWhiteNits=peak, GamePaperWhiteNits=white, UIPaperWhiteNits=white, HDRTonemap=1, Exposure=1, Contrast=1, Saturation=1, Blowout=1, ColorGradingIntensity=1, BloomIntensity=1, VignetteIntensity=1) | changes
    return {SETTINGS: shader.pack(SETTINGS, values)}


def run(shader, constants, textures, settings=None):
    return shader.run(COUNT, constants | (settings or {}), textures, PIXELS)["image"].astype(np.float64)


# ---- Checks ----

def compare_vanilla(name, ours, games, text, constants, game_constants, settings, game_textures=TEXTURES):
    """HDRTonemap off: the game's own output"""
    result = run(ours, constants, TEXTURES, get_settings(ours, HDRTonemap=0, **settings))
    for game_hash, game in games.items():
        reference = run(game, game_constants, game_textures)
        error = np.abs(result - reference).max()
        colors = reference[:, :3]
        check(f"{name} {game_hash} {text}", np.isfinite(result).all() and np.isfinite(reference).all() and error < 1e-4 and np.ptp(colors) > 0.1, f"largest difference {error:.1e}, range {colors.min():.3f} to {colors.max():.3f}")


def check_vanilla(name, ours, games, scale):
    for case, changes in CASES.items():
        if 3 not in changes or scale == (1.0, 1.0):
            constants = get_constants(changes, scale)
            compare_vanilla(name, ours, games, f"vanilla, {case}, scale {scale}", constants, constants, {})


def check_settings(name, ours, games):
    """Against the game with other inputs"""
    base, strong = get_constants(), {9: [0.012, 1.5, 0.8, 1.6]}
    compare = lambda *arguments: compare_vanilla(name, ours, games, *arguments)
    compare("Exposure 2", base, base, {"Exposure": 2}, TEXTURES | {1: constant(2.6)})
    compare("BloomIntensity 0", base, base, {"BloomIntensity": 0}, TEXTURES | {5: constant(0)})
    compare("VignetteIntensity 0.5, the gradient stays", get_constants(strong | CASES["gradient"]), get_constants({9: [0.012, 1.5, 0.4, 1.6]} | CASES["gradient"]), {"VignetteIntensity": 0.5})
    compare("ColorGradingIntensity 0", base, get_constants(NO_GRADE), {"ColorGradingIntensity": 0})
    compare("ColorGradingIntensity 0, encoded saturation", get_constants(CASES["all"]), get_constants(CASES["all"] | NO_GRADE), {"ColorGradingIntensity": 0})


def get_pivot(curve):
    """The curve's inflection after its toe, without the shader's formula"""
    c = np.linspace(0.001, 1.0, 200001)
    slope = np.gradient(hable(c, *curve), c)
    return max(0.18, c[np.argmax(slope)])


def get_light_ratios(code):
    light = np.maximum(code, 0.0) ** 2.2
    return light / np.maximum(light.max(1, keepdims=True), 1e-9)


def check_display_effects(name, ours):
    """HDRTonemap on, with each effect: the game's color below the pivot, and its hue"""
    for case, changes in CASES.items():
        constants = get_constants(NO_GRADE | changes)
        contrast = changes.get(11, [0, 0, 0, 1.06])[3]
        vanilla, open_map, shown = (run(ours, constants, TEXTURES | {1: constant(0.15)}, get_settings(ours, **settings))[:, :3] for settings in (dict(HDRTonemap=0), dict(peak=10000, white=10), dict(peak=600)))
        light = hable(get_pivot(TEXTBOOK), *TEXTBOOK) / hable(11.2, *TEXTBOOK)
        pivot = 0.5 + (1.055 * light ** (1 / 2.4) - 0.055 - 0.5) * contrast
        below = vanilla.max(1) < pivot - 0.01
        error = np.abs(open_map - vanilla)[below].max() if below.any() else np.inf
        check(f"{name}, HDR, {case}: the game's color below the pivot", error < 0.008, f"off by {error:.4f} in {below.mean():.0%} of the pixels, with the game's dither")
        seen = (vanilla.max(1) < min(0.99, 0.5 + 0.49 * contrast)) & (vanilla.max(1) > 0.25) & (vanilla.min(1) > 0.02)
        error = np.abs(get_light_ratios(shown) - get_light_ratios(vanilla))[seen].max() if seen.any() else np.inf
        check(f"{name}, HDR, {case}: the game's hue, within the peak", error < 0.05 and shown.min() >= 0 and shown.max() <= (600 / GAME_WHITE) ** (1 / 2.2) * PEAK_ERROR, f"ratios off by {error:.4f}, highest {shown.max():.3f}")


def check_display(name, ours):
    """HDRTonemap on, on a ramp of the scene's light without other effects"""
    ramp = np.sort(np.concatenate([np.linspace(0, 1, COUNT - 2048) ** 4 * 60, np.linspace(0.1, 0.6, 2048)]))
    order = PIXELS[1].astype(int) * WIDTH + PIXELS[0]
    clean = {11: [0, 0, 0, 1], 9: [0, 1, 0, 1], 4: [1, 1, 1, 1], 15: [1, 0, 0.5625, 0], **NO_GRADE}
    black = {1: constant(1), 3: constant(127 / 255), 5: constant(0), 6: constant(0)}

    def shade(color, changes, curve, scene_ramp=ramp, **settings):
        image = np.ones((HEIGHT, WIDTH, 4), F32)
        image[..., :3] = scene_ramp.reshape(HEIGHT, WIDTH, 1) * np.asarray(color)
        # Point samples: the interpolation's 8 bits aren't of interest
        return run(ours, get_constants(clean | changes, curve=curve), TEXTURES | black | {(1, 3): Spirv.PointTexture(image)}, get_settings(ours, **settings))[np.argsort(order), :3]

    for curve_name, curve in (("textbook curve", TEXTBOOK), ("captured curve", CAPTURED), ("long toe", LONG_TOE)):
        pivot = get_pivot(curve)
        for color in ((1, 1, 1), (1, 0.5, 0.2), (0.2, 0.3, 1)):
            for effect, changes in (("", {}), (", saturation 1.5 on the encoded color", {19: [1.5, 0, 0, 0], 24: [2, 0, 0, 0]}), (", contrast 1.1", {11: [0, 0, 0, 1.1]})):
                text = f"{name}, {curve_name}, {color}{effect}"
                vanilla = shade(color, changes, curve, HDRTonemap=0)
                peak_channel = np.argmax(color)
                below = ramp <= pivot
                # A display so bright that the display map does nothing there
                open_map = shade(color, changes, curve, peak=10000, white=10)
                error = np.abs(open_map - vanilla)[below].max()
                check(f"{text}: the game's color below the pivot", error < 0.006, f"off by {error:.4f} up to {pivot:.3f}, with the game's dither of 0.004")
                steps = np.diff(open_map[:, peak_channel]) / np.maximum(np.diff(ramp), 1e-6)
                near = np.abs(ramp[1:] - pivot) < 0.02
                check(f"{text}: no step at the pivot", np.ptp(steps[near]) < 0.35 * np.median(steps[near]), f"slopes {steps[near].min():.3f} to {steps[near].max():.3f}")
                # The curve's tangent there, encoded as the game does. The rolloff of the bright display takes a little.
                tested = (ramp > pivot) & (ramp < 8)
                slope = (hable(pivot + 1e-4, *curve) - hable(pivot - 1e-4, *curve)) / 2e-4
                tangent = (hable(pivot, *curve) + (ramp[tested] - pivot) * slope) / hable(11.2, *curve)
                expected = 0.5 + (1.055 * tangent ** (1 / 2.4) - 0.055 - 0.5) * changes.get(11, [0, 0, 0, 1])[3]
                error = np.abs(open_map[tested, peak_channel] / expected - 1).max()
                check(f"{text}: the curve's tangent above the pivot", error < 0.002, f"off by {error:.2%} up to {expected.max():.2f}")
                for mode, peak in ((HDR, 1000), (HDR, 450), (SDR, 80)):
                    result = shade(color, changes, curve, mode=mode, peak=peak)
                    highest, limit = result.max(1), (peak / (GAME_WHITE if mode == HDR else 80)) ** (1 / 2.2)
                    check(f"{text}, {'HDR' if mode == HDR else 'SDR'} {peak} nits: finite, monotonic, within the peak", np.isfinite(result).all() and result.min() >= 0 and (np.diff(highest) > -1e-5).all() and highest.max() <= limit * PEAK_ERROR, f"{highest.max():.4f} of {limit:.4f}")
                    if mode == HDR:
                        # The channels' ratios of light are those of the game's color, where it isn't clipped
                        seen = (vanilla.max(1) < 0.99) & (vanilla.max(1) > 0.2) & (vanilla.min(1) > 0)
                        error = np.abs(get_light_ratios(result) - get_light_ratios(vanilla))[seen].max()
                        check(f"{text}, HDR {peak} nits: the game's hue", seen.any() and error < 0.03, f"ratios off by {error:.4f}, with the game's dither")
    gray = shade((1, 0.5, 0.2), {}, TEXTBOOK, Saturation=0)
    check(f"{name}: Saturation 0 is gray", np.ptp(gray, axis=1).max() < 1e-3)
    for curve_name, curve in (("textbook curve", TEXTBOOK), ("captured curve", CAPTURED), ("long toe", LONG_TOE)):
        for color in ((1, 0.5, 0.2), (0.2, 0.3, 1)):
            for effect, changes in (("", {}), (", saturation 1.5 on the encoded color", {19: [1.5, 0, 0, 0], 24: [2, 0, 0, 0]})):
                text = f"{name}, {curve_name}, {color}{effect}"
                game, half, none = (shade(color, changes, curve, Blowout=blowout) for blowout in (1, 0.5, 0))
                below, bright = ramp <= get_pivot(curve), ramp > 4
                lowest = [get_light_ratios(result).min(1) for result in (game, half, none)]
                check(f"{text}: Blowout leaves what is below the pivot", np.abs(none - game)[below].max() < 1e-4)
                # On a display so bright that the display map does nothing there
                light = [(shade(color, changes, curve, peak=10000, white=10, Blowout=blowout) ** 2.2 @ [0.2126, 0.7152, 0.0722])[(ramp > 0.01) & (ramp < 4)] for blowout in (1, 0.5, 0)]
                error = max(np.abs(other / light[0] - 1).max() for other in light[1:])
                check(f"{text}: Blowout keeps the luminance", error < 0.01, f"off by {error:.2%}")
                check(f"{text}: Blowout 0 is monotonic", (np.diff(none.max(1)) > -1e-5).all())
                check(f"{text}: less Blowout, more color", (lowest[2] <= lowest[1] + 1e-5).all() and (lowest[1] <= lowest[0] + 1e-5).all() and (lowest[2][bright] < lowest[0][bright] - 0.02).all(), "lowest channel at the end " + ", ".join(f"{value[-1]:.3f}" for value in lowest))
                check(f"{text}: Blowout 0 doesn't whiten further up", np.ptp(lowest[2][ramp > 20]) < 0.05, f"{np.ptp(lowest[2][ramp > 20]):.4f}")
                check(f"{text}: Blowout 0 has no step, within the peak", np.isfinite(none).all() and none.min() >= 0 and np.abs(np.diff(none, axis=0)).max() < 1.5 * np.abs(np.diff(game, axis=0)).max() + 1e-3 and none.max() <= (1000 / GAME_WHITE) ** (1 / 2.2) * PEAK_ERROR)
    check(f"{name}: Contrast 1.2 darkens the shadows, brightens the highlights", (lambda a, b: (a[(ramp > 0.01) & (ramp < 0.05)] < b[(ramp > 0.01) & (ramp < 0.05)]).all() and a[np.searchsorted(ramp, 3), 0] > b[np.searchsorted(ramp, 3), 0])(shade((1, 1, 1), {}, TEXTBOOK, Contrast=1.2), shade((1, 1, 1), {}, TEXTBOOK)))


def check_broken_input(name, ours):
    image = np.ones((HEIGHT, WIDTH, 4), F32)
    image[::3, ::5, 0] = np.nan
    image[1::3, ::4, 1] = np.inf
    image[2::3, ::7, :3] = -5
    image[4::9, 1::6, :3] = 1e30
    textures = TEXTURES | {(1, 3): Texture(image)}
    for tonemap in (0, 1):
        for mode in (SDR, HDR):
            for case in ("plain", "dark vision", "saturation 1.4 on the encoded color", "all"):
                result = run(ours, get_constants(CASES[case]), textures, get_settings(ours, mode=mode, HDRTonemap=tonemap))
                check(f"{name}, tonemap {tonemap}, mode {mode}, {case}: NaN, Inf, negative and huge light stay finite", np.isfinite(result).all() and result.min() >= 0, f"{result.min():.3f} to {result.max():.3f}")
    # What the scene had is black to all that is added to it. Point samples: a filter mixes before the shader can tell.
    dark = scene.copy()
    dark[1::3, ::4, :3] = -5
    dark[::5, 1::7, 1] = -0.02
    for case in ("plain", "all"):
        ours_dark, ours_black = (run(ours, get_constants(CASES[case]), TEXTURES | {(1, 3): Spirv.PointTexture(image)}, get_settings(ours)) for image in (dark, np.maximum(dark, 0)))
        check(f"{name}, {case}: a negative scene is black", np.array_equal(ours_dark, ours_black))
    # A pixel at the exact center, where the game divides by 0
    center = get_constants({9: [0.012, 0.5, 0, 1]})
    pixel = (HEIGHT // 2) * WIDTH + WIDTH // 2
    center[1, 0] = pack([[1 / WIDTH, 1 / HEIGHT, 0.5 / (WIDTH // 2 + 0.5), 0.5 / (HEIGHT // 2 + 0.5)]]) + center[1, 0][16:]
    result = run(ours, center, TEXTURES | {3: constant(127 / 255)}, get_settings(ours, HDRTonemap=0))[pixel]
    check(f"{name}: finite at the center", np.isfinite(result).all() and result[:3].max() > 0, str(np.round(result, 3)))


# Each a fault that was easy to make: what of Tonemap.hlsl is replaced, and by what
MUTATIONS = {
    "bloom at the undistorted uv, as in Wolfenstein II": ("SAMPLE(BloomMap, uv * ResolutionScale.zw)", "SAMPLE(BloomMap, undistortedUV)"),
    "uv by the scale row in place of the view size": ("uv * RenderViewSize.zw", "uv * ResolutionScale.zw"),
    "encoded saturation lost": ("ColorCorrectionMasterSaturation.x > 1.0 ?", "false ?"),
    "circle and square swapped": ("lerp(GetSquareVignette(position), 1.0 - length(position), VignetteParms.x)", "lerp(1.0 - length(position), GetSquareVignette(position), VignetteParms.x)"),
    "a negative scene": ("max(0.0, SAMPLE(SceneMap, ClampToScaled(uv, ResolutionScale.xy, PositionToViewTexture.zw)).rgb)", "SAMPLE(SceneMap, ClampToScaled(uv, ResolutionScale.xy, PositionToViewTexture.zw)).rgb"),
    "cell edges twice as wide": ("edgeDistance < 0.02", "edgeDistance < 0.04"),
    "gain from the pivot's own light": ("max(0.0, c - pivot) * slope", "0.0"),
    "pivot always at mid gray": ("return min(max(root, MidGray), 1.0);", "return MidGray;"),
    "gain 2% too high": ("max(1.0, light.x / max(light.y, FLT_MIN))", "1.02 * max(1.0, light.x / max(light.y, FLT_MIN))"),
    "display map left out": ("GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, 0.0, 0.0)", "color"),
    "Blowout the other way around": ("color, blowout);", "color, 1.0 - blowout);"),
    "Blowout that dims colorful lights": ("color *= luminance / max(GetLuminance(color, CS_BT709), FLT_MIN);", ""),
    "Blowout without the encoded saturation": ("ApplyEncodedSaturation(EncodeToneMapped(ToneCurveWithoutShoulder(c), gamma), saturation)", "EncodeToneMapped(ToneCurveWithoutShoulder(c), gamma)"),
    "cameras before the grade's scale": ("   color = color * scale.rgb + scale.a;\n#if TONEMAP_CCTV\n   color = ApplyCameraColors(color, undistortedUV, lensUV);\n#endif\n", "#if TONEMAP_CCTV\n   color = ApplyCameraColors(color, undistortedUV, lensUV);\n#endif\n   color = color * scale.rgb + scale.a;\n"),
    "grain's channels swapped": ("float3(0.95, 1.0, 0.98)", "float3(1.0, 0.95, 0.98)"),
}


def run_check(function, arguments):
    function(*arguments)
    taken, results[:] = results[:], []
    return taken


def check_all(pool, ours, games):
    jobs = []
    for name, shader in ours.items():
        jobs += [(check_vanilla, (name, shader, games[name], scale)) for scale in ((1.0, 1.0), (0.75, 0.75), (0.5, 0.875))]
        jobs += [(check_settings, (name, shader, games[name])), (check_display_effects, (name, shader)), (check_broken_input, (name, shader))]
    # The cameras' patterns hide a ramp. The code after them is the same.
    jobs.append((check_display, ("Tonemap", ours["Tonemap"])))
    for taken in pool.map(run_check, *zip(*jobs)):
        results.extend(taken)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("spirv")
    parser.add_argument("--mutations", action="store_true")
    arguments = parser.parse_args()
    with tempfile.TemporaryDirectory() as output, concurrent.futures.ProcessPoolExecutor(8) as pool:
        originals = {name: {game_hash: os.path.join(arguments.spirv, game_hash + ".cs.spv") for game_hash in hashes} for name, hashes in SHADERS.items()}
        games = {name: {game_hash: flatten(path, os.path.join(output, game_hash)) for game_hash, path in files.items()} for name, files in originals.items()}
        ours, unflattened = compile_ours(GAME, output)
        for name, files in originals.items():
            for game_hash, path in files.items():
                check_interface(name, unflattened[name], Spirv.Shader(path), game_hash)
        check_all(pool, ours, games)
        count = len(results)
        failures = take_results()
        print(f"{count} checks, {len(failures)} failures")
        if arguments.mutations and not failures:
            with open(os.path.join(GAME, "Includes", "Tonemap.hlsl"), encoding="utf-8") as file:
                source = file.read()
            folder = os.path.join(output, "mutated")
            os.makedirs(os.path.join(folder, "Includes"))
            for name in os.listdir(GAME):
                if name.startswith("Tonemap"):
                    shutil.copy(os.path.join(GAME, name), folder)
            for text, (old, new) in MUTATIONS.items():
                assert source.count(old) == 1, text
                with open(os.path.join(folder, "Includes", "Tonemap.hlsl"), "w", encoding="utf-8") as file:
                    file.write(source.replace(old, new))
                check_all(pool, compile_ours(folder, output, ((0, 0),))[0], games)
                caught = take_results(quiet=True)
                print(f"{'ok  ' if caught else 'FAIL'} mutation, {text}: {len(caught)} checks fail{', first: ' + caught[0] if caught else ''}")
                failures += [] if caught else [text]
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
