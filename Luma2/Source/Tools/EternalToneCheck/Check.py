"""DOOM Eternal: Luma's post process, final pass, screenshot and video shaders against the game's own, on the CPU (DoomToneCheck's Spirv.py), and the image without the UI
and the UI's alpha against the final pass. Random images and constants. No game and no GPU. And its code that tells the videos' range (VideosCheck.cpp), with --game also in the game's executables, which are only read.

    python Check.py <folder with the game's SPIR-V, <hash>.cs.spv and .ps.spv> [--game <DOOMEternal>] [--mutations]

--mutations: faults put into the shaders and Videos.hpp on purpose, each of which has to fail. VULKAN_SDK: for dxc and the SPIR-V tools."""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Native  # noqa: E402
import Spirv  # noqa: E402

F32 = np.float32
Texture = Spirv.Texture
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "DOOM Eternal", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
POST, FINAL, SHOTS, VIDEO, ADDITIVE = "PostProcess", "Final", "Screenshot", "Video", "VideoAdditive"
SHADERS = {POST: ("0EBF1051", "73C460A8"), FINAL: ("36EAB036",), SHOTS: ("61060496",), VIDEO: ("E67752B1",), ADDITIVE: ("B07C082A",)}
HUDLESS, UI_ALPHA = "Hudless", "UiAlpha"  # Luma's own passes
OWN_ENTRIES = {HUDLESS: "hudless_cs", UI_ALPHA: "ui_alpha_cs"}
STAGES = dict.fromkeys(SHADERS, "cs") | {VIDEO: "ps", ADDITIVE: "ps"} | dict.fromkeys(OWN_ENTRIES, "cs")
SETTINGS = (7, 13)
OWN_CBUFFER, OWN_SAMPLER, OWN_UAV = 48, 64, 96  # Where Core moves its own shaders' b0, s0 and u0 (Compiler::OWN_SPIRV_*_SHIFT)
SDR, HDR = 0, 1
WIDTH, HEIGHT = 96, 64
COUNT = WIDTH * HEIGHT
GAME_WHITE = 203
PEAK_ERROR = 1.002  # The rolloff's own, of light above 1e5
MARKER = 2.0  # The canvas' alpha of Luma's
HUDLESS_FILE = "Luma_DoomEternal_Hudless.hlsl"
results = []


def check(name, passed, detail=""):
    results.append((bool(passed), name, detail))


# ---- Shaders ----

class Shader(Spirv.Shader):
    """Also writes to a storage buffer: an array of uint32 in "buffers", changed in place. "texel": the one of an image that was written last."""

    def _execute(self, op, w, values, memory, pointers, incoming, mask, count):
        if op == 62 and len(pointers.get(w[0], ())) == 3:
            data, _, offset = pointers[w[0]]
            data[np.broadcast_to(offset // 4, mask.shape)[mask]] = np.broadcast_to(values[w[1]], mask.shape)[mask]
            return None
        if op == 99:
            self.texel = np.stack([np.broadcast_to(c, mask.shape).astype(np.int64) for c in values[w[1]]])
        return super()._execute(op, w, values, memory, pointers, incoming, mask, count)


def tool(name, *arguments, **options):
    return subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", name + ".exe"), *arguments], capture_output=True, text=True, **options)


def flatten(source, output):
    tool("spirv-opt", "--preserve-bindings", "-O", source, "-o", output, check=True)
    return Shader(output)


def compile_ours(folder, output, builds=((0, 0), (0, 1), (1, 1)), names=(*SHADERS, *OWN_ENTRIES)):
    """builds: DEVELOPMENT and TEST. Returns the shaders of the first."""
    defines = ["_VULKAN=1", "_D3D11=0", "_D3D12=0"] + [f"LUMA_{name}_CB_INDEX=b{slot}, space7" for name, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]
    jobs = {}
    for name in names:
        file, entry, options = f"{name}_{'_'.join('0x' + h for h in SHADERS.get(name, ()))}.{STAGES[name]}_5_0.hlsl", "main", []
        if name in OWN_ENTRIES:
            file, entry = HUDLESS_FILE, OWN_ENTRIES[name]
            options = ["-fvk-b-shift", str(OWN_CBUFFER), "0", "-fvk-s-shift", str(OWN_SAMPLER), "all", "-fvk-u-shift", str(OWN_UAV), "all", "-fspv-use-unknown-image-format"]
        for development, test in builds:
            command = [os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe"), "-T", STAGES[name] + "_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", *options, "-WX", "-I", folder, "-I", GAME, "-I", CORE]
            for define in [*defines, f"DEVELOPMENT={development}", f"TEST={test}", *["CPU_DEVELOPMENT=1"] * development]:
                command += ["-D", define]
            path = os.path.join(output, f"{name}{development}{test}")
            jobs[name, development, test] = path, subprocess.Popen([*command, os.path.join(folder, file), "-Fo", path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for (name, development, test), (path, job) in jobs.items():
        messages = job.communicate()[0]
        assert job.returncode == 0, messages[:800]
        validation = tool("spirv-val", "--target-env", "vulkan1.0", path)
        check(f"{name}, DEVELOPMENT {development}, TEST {test}: compiles without warnings, valid SPIR-V", validation.returncode == 0, validation.stderr[:400])
    return {name: Shader(os.path.join(output, name + "".join(map(str, builds[0])))) for name in names}


def check_interface(name, ours, game, game_hash):
    """Luma's reads no binding that the game doesn't fill, each as the same kind and with the same offsets"""
    theirs = game.bindings()
    kind = lambda value: value[0] if isinstance(value, tuple) else value
    found = {key: value for key, value in ours.bindings().items() if key != SETTINGS}
    wrong = [key for key, value in found.items() if key not in theirs or kind(value) != kind(theirs[key]) or (kind(value) == "buffer" and value[1:] != theirs[key][1:len(value)])]
    check(f"{name} {game_hash}: the game's bindings, offsets and group size", found and not wrong and ours.local_size == game.local_size, f"{len(found)} of {len(theirs)} bindings, wrong: {wrong}")


# ---- Inputs ----

rng = np.random.default_rng(5)
rows, columns = np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), indexing="ij")
PIXELS = [columns.ravel().astype(np.uint32), rows.ravel().astype(np.uint32), np.uint32(0)]


class Sampler:
    def __init__(self, wrap=False, point=False):
        self.wrap, self.kind = (wrap, wrap), Spirv.PointTexture if point else Texture

    def view(self, texture):
        return texture if isinstance(texture, Spirv.Texture3D) else self.kind(texture.texels, self.wrap)


def noise(highest=1.0, power=1.0, height=HEIGHT, width=WIDTH):
    return (rng.random((height, width, 4)) ** power * highest).astype(F32)


def blocks(highest, power=3.0):
    return np.kron(noise(highest, power, HEIGHT // 8, WIDTH // 8), np.ones((8, 8, 1))).astype(F32)


def constant(*value):
    return Texture(np.full((1, 1, 4), 1.0, F32) * np.resize(np.asarray(value, F32), 4))


def pack(values):
    return np.asarray(values, F32).tobytes()


def bits(value):
    """An integer that the shader takes out of a float"""
    return np.uint32(value).view(F32)


def make_scene():
    scene = blocks(12.0)
    scene[::7, ::5, :3] = 0.0
    scene[3::9, 2::11, :3] = 300.0
    return scene


def make_kernel():
    kernel = noise(1.0)
    kernel[:20, :, 3] = 0  # No blur
    kernel[20:30, :, 3] = 1  # All of it
    return kernel


SAMPLERS = {2: Sampler(wrap=True), 4: Sampler(), 10: Sampler(wrap=True, point=True), 12: Sampler(point=True), 15: Sampler(wrap=True), 18: Sampler(wrap=True), 21: Sampler()}
POST_TEXTURES = SAMPLERS | {3: Texture((127 / 255 + (noise() - 0.5) * 0.2).astype(F32)), 5: Texture(make_kernel()), 6: constant(1.3), 7: Texture(blocks(3.0)), 8: Texture(noise()), 9: Texture(noise(2)),
                            11: Texture(1 - (1 / (3 + columns[..., None] * 0.05 + rows[..., None] * 0.11 + np.zeros(4))).astype(F32)), 13: Texture(noise()), 14: Texture(noise(height=16)), 16: Texture(noise()), 17: Texture(noise()), 19: Texture(noise()), 20: Texture(noise()), 22: Spirv.Texture3D(np.zeros((2, 2, 2, 4))),
                            (1, 1): Texture(noise()), (1, 2): Texture(noise(height=512, width=512)), (1, 3): Texture(blocks(2.0)), (1, 4): Texture(make_scene()), (1, 5): Texture(noise()), (1, 6): Texture(noise(1.5)), (1, 7): Texture(noise()), (1, 8): Texture(blocks(2.0)),
                            (1, 10): Spirv.Texture3D((rng.random((8, 8, 8, 4)) * 4).astype(F32)), (1, 11): Texture((rng.integers(0, 256, (HEIGHT, WIDTH // 2, 4)) / 255).astype(F32)), (1, 12): Texture(noise()), (1, 14): Texture(noise()), (1, 17): Texture(noise())}

SCALARS = ["depthrange", "depthbias", "tl_x", "tl_y", "tl_z", "dx_x", "dx_y", "dx_z", "dy_x", "dy_y", "dy_z", "o_x", "o_y", "o_z", "d_x", "d_y", "d_z", "bounds", "cascades", "g_x", "g_y", "g_z", "minstops", "midpoint", "maxstops", "aspect", "rendermode", "time", "doublevision", "radialblurs",
           "calibration", "lutsize", "hdrsaturation", "forcesubpixel"]
VIEW = dict.fromkeys(SCALARS, 0) | {"tl_x": -1, "tl_y": 2, "tl_z": 0.6, "dx_x": 2, "dx_y": 0.1, "dy_z": -1.2, "o_x": 120.3, "o_y": -45.7, "o_z": 11.1, "aspect": WIDTH / HEIGHT, "time": 3.7, "lutsize": 8, "hdrsaturation": 1}
INSTANCE = {"vhs2": [2, 0.5, 4, 0], "visor": [0] * 4, "vhs0": [0.6, 0, 0.3, 0.4], "vhs1": [1.03, 3.0, 40.0, 0.9], "vhs3": [0.7, 0, 0, 0], "tonemap": [0.9, 0.2, 0.3, 0], "desaturate": [0] * 4, "fill": [0] * 4, "fasttravel": [0] * 4, "fade": [0] * 4,
            "underwater": 0, "aberration": 0, "aberrationpower": 2, "flags": 0, "lumthreshold": 0, "grading": 0, "vignettepower": 2, "vignettescale": 0, "highlightflags": 0, "masks": 0, "vignettes": 0}
MENU = (0.22, 0.3, 0.0333333, 0.03, 0.002, 2.4928)  # A, B, W, P, R, scale: captured
LEVEL = (0.264, 0.3, 0.0333333, 0.03, 0.002, 2.26744)  # Captured
OTHER_GAME = (0.55, 0.3, 0.02667, 0.03, 0.0016, 1.249)  # Of a Wolfenstein II cutscene
LONG_TOE = (0.3, 0.1, 0.002 / 0.06, 0.01, 0.002, 1.5)  # Made up: its pivot is above mid gray
MASKS = [[bits(0xC0805020), 2, 0.8, 1.1], [bits(0x60FF30FF), 9, 0.95, 0.9], [0, 1, 1, 1], [bits(0xFFFFFFFF), 2, 0.5, 1]]  # The third ends the list
VIGNETTES = [[bits(0xFF400000), 1.5, 2], [bits(0x20E08000), 0.8, 1], [bits(0xFFFFFF00), 5, 1]]


def get_post_constants(case=None, **changes):
    """case: also has rows of the view's constants, by index"""
    changes = (case or {}) | changes
    a, b, w, p, r, scale = changes.pop("curve", LEVEL)
    view = [[0] * 4 for _ in range(21)]
    view[0], view[2], view[4] = [0, 0, 0.0, 2.0], [WIDTH, HEIGHT, 1 / WIDTH, 1 / HEIGHT], [changes.pop("frame", 5), 0, 0, 0]
    view[17], view[18] = np.array([70345, 1678, 0, 0], np.int32).astype(F32), changes.pop("filter", [1, 0.9, 1.1, 0.8])
    view[19], view[20] = [a, b, 0.123, w], [p, r, scale, 0]
    for row in [row for row in changes if isinstance(row, int)]:
        view[row] = changes.pop(row)
    scalars = VIEW | {key: changes.pop(key) for key in list(changes) if key in VIEW}
    data = pack(view) + b"".join(np.uint32(value).tobytes() if key in ("cascades", "rendermode") else pack(value) for key, value in scalars.items()) + bytes(8)
    instance = INSTANCE | changes
    assert set(instance) == set(INSTANCE), changes
    packed = pack([0, 0, 1 / WIDTH, 1 / HEIGHT]) + b"".join(pack(value) for value in instance.values()) + bytes(4)
    return {0: data, 1: bytes(1024), (1, 0): packed, (1, 9): pack([9, 0.7, 9, 9]), (1, 13): pack(np.arange(16) / 9), (1, 15): pack(MASKS), (1, 16): pack([[*row, 0] for row in VIGNETTES])}


def overlay(first, tint, parms0, parms1):
    return {first: tint, first + 1: parms0, first + 2: parms1}


POST_CASES = {
    "plain": {}, "the menu's curve": {"curve": MENU}, "frame 6": {"frame": 6}, "no dither": {"forcesubpixel": 1},
    "a fixed exposure": {"tonemap": [1, 0.1, 0.4, 0.6]},
    "under water": {"underwater": 1}, "out of water": {"underwater": 0.4},
    "double vision": {"doublevision": 0.8}, "radial blur": {"radialblurs": 2}, "Gaussian blur": {3: [0, 0, 1, 0]}, "double vision with blur": {"doublevision": 0.5, "radialblurs": 1},
    "aberration": {"aberration": 0.2}, "aberration, a low power": {"aberration": 0.05, "aberrationpower": 0.5},
    "rain": {"flags": bits(16)}, "drops on the visor": {"visor": [1, 0, 0, 0]}, "luminance scale": {"lumthreshold": 0.1}, "calibration image": {"calibration": 1}, "grading LUT": {"grading": 1}, "grading LUT, frame 11": {"grading": 1, "frame": 11},
    "vignette": {"vignettescale": 2.5, 5: [0.1, 0.02, 0.05, 0]},
    "highlights, all desaturated": {"highlightflags": bits(1), "desaturate": [0.9, 1, 1.2, 0.8], "fill": [2, 0.5, 0, 0.7]}, "highlights, some desaturated": {"highlightflags": bits(10), "desaturate": [0.9, 1, 1.2, 0.8]}, "highlights with auras": {"highlightflags": bits(12), "desaturate": [1, 1, 1, 0.5]},
    "ping": {6: [121, -42, 11.5, 14], "tl_x": -0.2, "tl_z": 0.15, "dx_x": 0.4, "dx_y": 0.02, "dy_z": -0.3},
    "fast travel": {"fasttravel": [0.4, 0.7, 2, 0.8]}, "fast travel, later": {"fasttravel": [0.4, 0.7, 2, 1.8], "time": 4.2},
    "masks": {"masks": 1}, "screen vignettes": {"vignettes": 3}, "one screen vignette": {"vignettes": 1},
    "overlay 0, flowing": overlay(7, [1, 0.5, 0.2, 0.8], [1.5, 2, 3, 0.1], [2, 3, 0, 1.5]), "overlay 0, added": overlay(7, [1, 0.5, 0.2, -0.8], [1.5, 1, 3, 0], [1, 1, 0, -2]),
    "overlay 1, masked": overlay(10, [0.3, 1.5, 0.2, 0.8], [2, 1, 3, 0], [2, 3, 1, 1.5]) | {"masks": 1}, "overlay 2, flowing and masked": overlay(13, [0.3, 0.5, 2, 1], [2, 1, 2, 0.2], [1, 2, 1, 1]) | {"masks": 1},
    "interference": {16: [0.6, 0, 0, 0]}, "fade": {"fade": [0.5, 0.1, 0.9, 0.4]},
    **{f"render mode {mode}": {"rendermode": mode} for mode in range(1, 8)}, "render mode 5, later": {"rendermode": 5, "time": 0.4, "vhs1": [0.9, 9, 90, 0.5]},
    "render mode 3 with aberration": {"rendermode": 3, "aberration": 0.2},
}
POST_CASES["all"] = {key: value for case in ("out of water", "double vision with blur", "aberration", "rain", "drops on the visor", "luminance scale", "grading LUT", "vignette", "highlights with auras", "fast travel", "masks", "screen vignettes", "overlay 0, flowing", "overlay 1, masked", "interference", "fade") for key, value in POST_CASES[case].items()}
STILL = {3: constant(127 / 255, 127 / 255, 0)}  # No distortion: the ping's neighbors are one pixel away


def get_settings(shader, mode=HDR, peak=1000, white=GAME_WHITE, ui=None, **changes):
    if mode == SDR:
        peak = white = ui = 80
    values = dict(DisplayMode=mode, PeakWhiteNits=peak, GamePaperWhiteNits=white, UIPaperWhiteNits=ui or white, PostProcessSpaceType=0, VanillaEncodingType=1, GammaCorrectionType=1, UIDrawType=2, HDRTonemap=1, Exposure=1, Contrast=1, Saturation=1, Blowout=1, ColorGradingIntensity=1, BloomIntensity=1, VignetteIntensity=1) | changes
    return {SETTINGS: shader.pack(SETTINGS, values)}


def run(shader, constants, textures, settings=None):
    return shader.run(COUNT, constants | (settings or {}), textures, PIXELS)["image"].astype(np.float64)


# ---- The post process ----

def compare_post(ours, games, text, constants, game_constants, settings, textures=POST_TEXTURES, game_textures=None):
    """HDRTonemap off: the game's own output. Relative, for what the game clips"""
    result = run(ours, constants, textures, get_settings(ours, HDRTonemap=0, **settings))
    for game_hash, game in games.items():
        reference = run(game, game_constants, game_textures or textures)
        error = np.abs(result - reference).max()
        check(f"Post process {game_hash} {text}", np.isfinite(result).all() and np.isfinite(reference).all() and error < 2e-4 and np.ptp(reference[:, :3]) > 0.1, f"largest difference {error:.1e}, up to {reference[:, :3].max():.3f}")


def check_post_vanilla(ours, games, case):
    constants = get_post_constants(POST_CASES[case])
    compare_post(ours, games, f"vanilla, {case}", constants, constants, {}, POST_TEXTURES | (STILL if case == "ping" else {}))


def check_post_settings(ours, games):
    """Against the game with other inputs"""
    base = get_post_constants()
    compare_post(ours, games, "Exposure 2", base, base, {"Exposure": 2}, game_textures=POST_TEXTURES | {6: constant(2.6)})
    compare_post(ours, games, "BloomIntensity 0", base, base, {"BloomIntensity": 0}, game_textures=POST_TEXTURES | {7: constant(0)})
    compare_post(ours, games, "VignetteIntensity 0", get_post_constants(vignettescale=2.5), base, {"VignetteIntensity": 0})
    compare_post(ours, games, "ColorGradingIntensity 0", get_post_constants(grading=1), get_post_constants(filter=[1, 1, 1, 1]), {"ColorGradingIntensity": 0})


def hable(c, curve):
    a, b, w, p, r, scale = curve
    return ((c * (a * c + p) + r) / (c * (a * c + b) + 0.06) - w) * scale


def encode(light):
    return np.where(light > 0.0031308, 1.055 * np.maximum(light, 1e-9) ** (1 / 2.4) - 0.055, light * 12.92)


def get_pivot(curve):
    """The curve's inflection after its toe, without the shader's formula"""
    c = np.linspace(0.001, 1.0, 200001)
    return max(0.18, c[np.argmax(np.gradient(hable(c, curve), c))])


def get_light_ratios(code):
    light = np.maximum(code, 0.0) ** 2.2
    return light / np.maximum(light.max(1, keepdims=True), 1e-9)


RAMP = np.sort(np.concatenate([np.linspace(0, 1, COUNT - 2048) ** 4 * 60, np.linspace(0.1, 0.6, 2048)]))
CLEAN = {"tonemap": [1, 0, 0, 1], "filter": [1, 1, 1, 1], "forcesubpixel": 1}


def shade_light(ours, light, constants, textures, **settings):
    """The scene's light, one color per pixel, without effects. Point samples: the interpolation's 8 bits aren't of interest."""
    image = np.ones((HEIGHT, WIDTH, 4), F32)
    image[..., :3] = np.reshape(light, (HEIGHT, WIDTH, 3))
    return run(ours, get_post_constants(CLEAN, **constants), POST_TEXTURES | STILL | {4: Sampler(point=True), (1, 4): Texture(image), (1, 8): constant(0)} | textures, get_settings(ours, **settings))[:, :3]


def shade(ours, color, curve, **settings):
    return shade_light(ours, RAMP[:, None] * np.asarray(color), {"curve": curve}, {}, **settings)


def check_display(ours, curve_name, curve):
    pivot = get_pivot(curve)
    below = RAMP <= pivot
    for color in ((1, 1, 1), (1, 0.5, 0.2), (0.2, 0.3, 1)):
        text = f"{curve_name}, {color}"
        vanilla, open_map = shade(ours, color, curve, HDRTonemap=0), shade(ours, color, curve, peak=10000, white=10)  # A display so bright that the display map does nothing there
        error = np.abs(open_map - vanilla)[below].max()
        check(f"{text}: the game's color below the pivot", error < 0.003, f"off by {error:.4f} up to {pivot:.3f}")
        channel = np.argmax(color)
        steps = np.diff(open_map[:, channel]) / np.maximum(np.diff(RAMP), 1e-6)
        near = np.abs(RAMP[1:] - pivot) < 0.02
        check(f"{text}: no step at the pivot", np.ptp(steps[near]) < 0.35 * np.median(steps[near]), f"slopes {steps[near].min():.3f} to {steps[near].max():.3f}")
        tested = (RAMP > pivot) & (RAMP < 8)
        slope = (hable(pivot + 1e-4, curve) - hable(pivot - 1e-4, curve)) / 2e-4
        expected = encode(hable(pivot, curve) + (RAMP[tested] - pivot) * slope)
        error = np.abs(open_map[tested, channel] / expected - 1).max()
        check(f"{text}: the curve's tangent above the pivot", error < 0.003, f"off by {error:.2%} up to {expected.max():.2f}")
        for mode, peak in ((HDR, 1000), (HDR, 450), (SDR, 80)):
            result = shade(ours, color, curve, mode=mode, peak=peak)
            highest, limit = result.max(1), (peak / (GAME_WHITE if mode == HDR else 80)) ** (1 / 2.2)
            check(f"{text}, {'HDR' if mode == HDR else 'SDR'} {peak} nits: finite, monotonic, within the peak", np.isfinite(result).all() and result.min() >= 0 and (np.diff(highest) > -1e-5).all() and highest.max() <= limit * PEAK_ERROR, f"{highest.max():.4f} of {limit:.4f}")
            if mode == HDR:
                seen = (vanilla.max(1) > 0.2) & (vanilla.min(1) > 0)
                error = np.abs(get_light_ratios(result) - get_light_ratios(vanilla))[seen].max()
                check(f"{text}, HDR {peak} nits: the hue and whitening of the game's curve, before its clip", error < 0.005, f"ratios off by {error:.4f}")
        if color != (1, 1, 1):
            game, half, none = (shade(ours, color, curve, Blowout=blowout) for blowout in (1, 0.5, 0))
            lowest = [get_light_ratios(result).min(1) for result in (game, half, none)]
            bright = RAMP > 4
            check(f"{text}: Blowout leaves what is below the pivot", np.abs(none - game)[below].max() < 1e-4)
            check(f"{text}: less Blowout, more color", (lowest[2] <= lowest[1] + 1e-5).all() and (lowest[1] <= lowest[0] + 1e-5).all() and (lowest[2][bright] < lowest[0][bright] - 0.02).all())
            check(f"{text}: Blowout 0 is monotonic, within the peak", (np.diff(none.max(1)) > -1e-5).all() and none.max() <= (1000 / GAME_WHITE) ** (1 / 2.2) * PEAK_ERROR)
            light = [(shade(ours, color, curve, peak=10000, white=10, Blowout=blowout) ** 2.2 @ [0.2126, 0.7152, 0.0722])[(RAMP > 0.01) & (RAMP < 4)] for blowout in (1, 0)]
            check(f"{text}: Blowout keeps the luminance", np.abs(light[1] / light[0] - 1).max() < 0.01)


def check_contrast_and_saturation(ours):
    """On light, of the picture without them, on a display so bright that the display map does nothing: a power of the relative luminance around mid gray, then a scale of the RGB residual from it"""
    weights = [0.2126, 0.7152, 0.0722]
    light = np.random.default_rng(11).random((COUNT, 3)) ** 3 * 6
    show = lambda **settings: shade_light(ours, light, {}, {}, **{"peak": 10000, "white": 10} | settings)
    base = show() ** 2.2
    for contrast, saturation in ((1.4, 1), (0.6, 1), (1, 1.5), (1, 0.5), (1, 0), (1.4, 0.5), (0.7, 1.6)):
        color = base * ((base @ weights) / 0.18)[:, None] ** (contrast - 1)
        luminance = (color @ weights)[:, None]
        expected = np.maximum(luminance + (color - luminance) * saturation, 0) ** (1 / 2.2)
        shown = show(Contrast=contrast, Saturation=saturation)
        error = np.abs(shown - expected).max()
        check(f"Contrast {contrast}, Saturation {saturation}: as calculated apart", error < 0.01, f"off by {error:.4f}, up to {expected.max():.2f}, {np.abs(expected - base ** (1 / 2.2)).max():.2f} away from neither")
    for name, settings in (("HDR Tonemap off", {"HDRTonemap": 0}), ("SDR", {"mode": SDR})):
        check(f"Contrast and Saturation, {name}: do nothing", (show(**settings) == show(Contrast=1.4, Saturation=0.5, **settings)).all())


def check_moving_curve(ours):
    """The game changes the curve from level to level: on the way from one to another the picture moves evenly, for any light"""
    for name, first, last in (("the menu's to the level's", MENU, LEVEL), ("the level's to another game's", LEVEL, OTHER_GAME)):
        frames = np.stack([shade(ours, (1, 0.5, 0.2), tuple(np.add(first, np.multiply(np.subtract(last, first), t)))) for t in np.linspace(0, 1, 17)])
        steps = np.abs(np.diff(frames, axis=0)).max((1, 2))
        total = np.abs(frames[-1] - frames[0]).max()
        check(f"From {name}: no jump", 0 < steps.max() < 3 * total / 16 + 1e-4, f"largest step {steps.max():.4f} of {total:.4f}")


# ---- Luma's read of the grading LUT ----

def get_lut_position(light, size):
    return np.clip(light / 100, 0, 1) ** 0.25 * (size - 1)


def interpolate_lut(texels, position):
    """Tetrahedral, of the nodes to the power of 0.25: from the cell's lowest corner one axis at a time, the largest fraction's first"""
    node = np.minimum(position.astype(int), len(texels) - 2)
    fraction = position - node
    order = np.argsort(-fraction, 1)
    read = lambda: np.maximum(texels[node[:, 2], node[:, 1], node[:, 0], :3].astype(float), 0) ** 0.25
    result, before = read(), 0
    for axis in order.T:
        before = read()
        node[np.arange(len(node)), axis] += 1
        result = result + (read() - before) * fraction[np.arange(len(node)), axis][:, None]
    return result ** 4


class TetrahedralLUT(Spirv.Texture3D):
    """In the game's own shader: what its sample would be with Luma's interpolation"""

    def sample(self, *uvw):
        size = len(self.texels)
        position = np.clip(np.stack(np.broadcast_arrays(*uvw), -1).astype(float) * size - 0.5, 0, size - 1)
        return np.concatenate([interpolate_lut(self.texels, position), np.ones((len(position), 1))], 1).astype(F32)


class WatchedLUT(Spirv.Texture3D):
    """Keeps which nodes were read"""

    def __init__(self, texels):
        super().__init__(texels)
        self.nodes = []

    def fetch(self, *node):
        self.nodes.append(np.stack(node, -1))
        return super().fetch(*node)


LUT_SIZE = 33
NODES = 100 * (np.arange(LUT_SIZE) / (LUT_SIZE - 1)) ** 4
NEUTRAL_LUT = np.ones((LUT_SIZE,) * 3 + (4,), np.float16)  # As the game's files
NEUTRAL_LUT[..., :3] = np.stack(np.meshgrid(NODES, NODES, NODES, indexing="ij")[::-1], -1)
GRADING = {"grading": 1, "lutsize": LUT_SIZE}


def check_grading_lut(ours):
    colors = np.random.default_rng(7).random((COUNT, 3))
    colors = colors ** 4 * np.where(np.arange(COUNT) % 2, 100, 2)[:, None]
    colors[:600] = colors[:600, :1]  # Equal fractions: gray, then pairs
    for i in range(3):
        colors[600 + i * 200:800 + i * 200, i] = colors[600 + i * 200:800 + i * 200, i - 1]
    colors[1200:1233] = NODES[:, None]
    colors = colors.astype(F32).astype(float)
    texels = (np.random.default_rng(8).random((LUT_SIZE,) * 3 + (4,)) ** 2 * 4).astype(F32)
    texels[np.random.default_rng(9).random(texels.shape) < 0.05] = -0.5  # Read as 0
    position = get_lut_position(colors, LUT_SIZE)
    orders = np.unique(np.argsort(-(position - np.floor(position)), 1)[1233:], axis=0, return_counts=True)[1]
    check("Grading LUT: the colors cover the six orders of the fractions", len(orders) == 6 and orders.min() > 500, f"{orders}")
    expected = interpolate_lut(texels, position)
    edges = np.resize([[0, 0, 0], [100, 100, 100], [100, 0, 3], [0.2, 100, 100], [100.001, 1, 200], [1e4, 1e30, 1e6], [-1, 5, -1e30], [1e-30, 1e-12, 100.0]], (COUNT, 3))
    for name, settings in (("HDR", {}), ("SDR", {"mode": SDR})):
        plain = shade_light(ours, colors, {}, {}, **settings)
        neutral = shade_light(ours, colors, GRADING, {(1, 10): Spirv.Texture3D(NEUTRAL_LUT)}, **settings)
        error = np.abs(neutral - plain).max()
        check(f"Grading LUT, {name}: a neutral one changes nothing", error < 5e-4, f"largest difference {error:.1e}")
        graded, later = (shade_light(ours, colors, GRADING | {"frame": frame}, {(1, 10): Spirv.Texture3D(texels)}, **settings) for frame in (5, 11))
        error = np.abs(graded - shade_light(ours, expected, {}, {}, **settings)).max()
        check(f"Grading LUT, {name}: tetrahedral, between encoded nodes", error < 2e-4 and np.ptp(graded) > 0.5, f"largest difference {error:.1e}")
        check(f"Grading LUT, {name}: the same in every frame", (graded == later).all())
        lut = WatchedLUT(texels)
        result = shade_light(ours, edges, GRADING, {(1, 10): lut}, **settings)
        error = np.abs(result - shade_light(ours, interpolate_lut(texels, get_lut_position(edges, LUT_SIZE)), {}, {}, **settings)).max()
        check(f"Grading LUT, {name}: 0, 100, above it and negative", error < 2e-4, f"largest difference {error:.1e}")
        broken = edges.copy()
        broken[::2, 0], broken[1::4, 1], broken[3::4, 2], broken[::5] = np.nan, np.inf, -np.inf, np.nan
        result = shade_light(ours, broken, GRADING, {(1, 10): lut}, **settings)
        check(f"Grading LUT, {name}: NaN and Inf stay finite", np.isfinite(result).all() and result.min() >= 0, f"{result.min():.3f} to {result.max():.3f}")
        nodes = np.concatenate(lut.nodes)
        check(f"Grading LUT, {name}: four reads, none outside of it", len(lut.nodes) == 8 and nodes.min() == 0 and nodes.max() == LUT_SIZE - 1, f"{len(lut.nodes)} for two pictures, nodes {nodes.min()} to {nodes.max()}")


def check_infinite_light(ours, games):
    """An infinite channel is bright, whichever blends it goes through. The game's own curve and filter make NaN of one, so black: there Luma's differs on purpose, and the other pixels are the game's."""
    light = (np.random.default_rng(12).random((COUNT, 3)) ** 3 * 6).astype(F32)
    infinite = light.copy()
    infinite[::3, 0], infinite[::4, 1], infinite[::5, 2] = np.inf, np.inf, np.inf
    huge = np.where(np.isinf(infinite), F32(1e30), infinite)
    lit = np.isinf(infinite).any(1)
    lut = {(1, 10): Spirv.Texture3D(NEUTRAL_LUT)}
    graded, filtered = {"filter": [1, 0.9, 1.1, 0.8]}, {"filter": [1, 0.9, 1.1, 1]}
    cases = [(f"{text}, {name}", (GRADING if on else {}) | filters, settings) for text, on, filters in (("the LUT", 1, {}), ("the LUT and a filter", 1, graded), ("no LUT", 0, {}), ("a filter", 0, graded), ("a filter that keeps the saturation", 0, filtered))
             for name, settings in (("HDRTonemap 0", {"HDRTonemap": 0}), ("HDRTonemap 1", {}), ("HDRTonemap 1 in SDR", {"mode": SDR}), ("half the grading", {"ColorGradingIntensity": 0.5}), ("HDRTonemap 0, no grading", {"HDRTonemap": 0, "ColorGradingIntensity": 0}), ("no grading", {"ColorGradingIntensity": 0}))]
    for name, constants, settings in cases:
        first, second = (shade_light(ours, picture, constants, lut, **settings) for picture in (infinite, huge))
        lowest = first[lit].max(1).min()
        check(f"Infinite light, {name}: as light of 1e30, bright", (first == second).all() and lowest > 0.99, f"largest difference {np.abs(first - second).max():.1e}, the darkest {lowest:.3f}")
        broken, black = (shade_light(ours, np.where(np.isinf(infinite), F32(value), light), constants, lut, **settings) for value in (np.nan, 0))
        error = (broken - black)[lit].max()  # A filter spreads it to the other channels
        check(f"NaN, {name}: no brighter than no light", np.isfinite(broken).all() and error < 0.01, f"brighter by {error:.1e}")
        if settings == {"HDRTonemap": 0}:
            image = np.ones((HEIGHT, WIDTH, 4), F32)
            image[..., :3] = infinite.reshape(HEIGHT, WIDTH, 3)
            for game_hash, game in games.items():
                reference = run(game, get_post_constants(CLEAN, **constants), POST_TEXTURES | STILL | {4: Sampler(point=True), (1, 4): Texture(image), (1, 8): constant(0)} | lut)[:, :3]
                black = lit & (reference.max(1) < 1e-3)
                error = np.abs(first - reference)[~black].max()
                check(f"Infinite light, {name}: as the game's {game_hash}, where that one isn't black for it", error < 2e-4, f"largest difference {error:.1e}, the game's black in {black[lit].mean():.0%} of the infinite ones")


# The light that the effects add after the exposure
DARK_TEXTURES = {place: Texture(POST_TEXTURES[place].texels * F32(0.02)) for place in (9, (1, 17))} | {6: constant(0.02)}
DARK_COLORS = ("fade", "fasttravel", "fill", 7, 10, 13)
DARK_VIGNETTES = [[bits(0x08000000), 1.5, 2, 0], [bits(0x04100800), 0.8, 1, 0], [bits(0x10101000), 5, 1, 0]]


def check_post_display_effects(ours, case):
    """HDRTonemap on, with an effect: finite, within the peak, and the game's color where the picture is dark. Of the grading LUT: the game's with Luma's interpolation."""
    changes = dict(POST_CASES[case])
    compare_display(ours, case, changes, get_post_constants(changes, forcesubpixel=1), {})
    changes |= {key: [*np.multiply(changes[key][:3], 0.05), changes[key][3]] for key in DARK_COLORS if key in changes}
    if "tonemap" in changes:
        changes["tonemap"] = [*changes["tonemap"][:3], 0.01]
    dark = compare_display(ours, f"{case}, a dark picture", changes, get_post_constants(changes, forcesubpixel=1) | {(1, 16): pack(DARK_VIGNETTES)}, DARK_TEXTURES)
    check(f"HDR, {case}: has dark pixels to compare", dark > 300, f"{dark}")


def compare_display(ours, case, changes, constants, textures):
    textures = POST_TEXTURES | (STILL if case.startswith("ping") else {}) | textures
    reference = textures
    if "grading" in changes:
        frame = changes.get("frame", 5)
        texels = textures[1, 10].texels * np.where(np.arange(8) < 3, F32(0.02), F32(1))[:, None]  # Dark by red, for something to compare
        reference = textures | {(1, 2): constant((0.5 - frame % 8 * 1.618034) % 1), (1, 10): TetrahedralLUT(texels)}  # The noise at its middle, 0
        textures = textures | {(1, 10): Spirv.Texture3D(texels)}
    vanilla = run(ours, constants, reference, get_settings(ours, HDRTonemap=0))
    shown, sdr = (run(ours, constants, textures, get_settings(ours, **settings)) for settings in ({"peak": 600}, {"mode": SDR}))
    curve = changes.get("curve", LEVEL)
    dark = vanilla[:, :3].max(1) < min(encode(hable(0.18, curve)), 0.4) - 0.01
    error = np.abs(shown - vanilla)[dark][:, :3].max() if dark.any() else 0
    check(f"HDR, {case}: the game's color in the dark, within the peak", error < 0.01 and shown[:, :3].min() >= 0 and shown[:, :3].max() <= (600 / GAME_WHITE) ** (1 / 2.2) * PEAK_ERROR and sdr[:, :3].max() <= 1.0001, f"off by {error:.4f} in {dark.mean():.0%}, up to {shown[:, :3].max():.3f}")
    check(f"HDR, {case}: the canvas is marked, the vanilla one isn't", (shown[:, 3] == MARKER).all() and (sdr[:, 3] == MARKER).all() and (vanilla[:, 3] == 1).all())
    return dark.sum()


def check_post_broken_input(ours):
    image = make_scene()
    image[::3, ::5, 0] = np.nan
    image[1::3, ::4, 1] = np.inf
    image[2::3, ::7, :3] = -5
    image[4::9, 1::6, :3] = 1e30
    for tonemap in (0, 1):
        for mode in (SDR, HDR):
            for case in ("plain", "grading LUT", "aberration, a low power", "render mode 6", "render mode 7", "all"):
                result = run(ours, get_post_constants(POST_CASES[case]), POST_TEXTURES | {(1, 4): Texture(image)}, get_settings(ours, mode=mode, HDRTonemap=tonemap))
                check(f"Tonemap {tonemap}, mode {mode}, {case}: NaN, Inf, negative and huge light stay finite", np.isfinite(result).all() and result.min() >= 0, f"{result.min():.3f} to {result.max():.3f}")


def check_post_negative_scene(ours):
    """What the game's own DLSS can leave in 16 bit is black, as in the game's format, before the bloom and the exposure"""
    negative = make_scene()
    negative[::3, ::5, :3] = -5
    negative[1::3, ::4, 1] = -0.02
    black = np.maximum(negative, 0)
    for tonemap in (0, 1):
        for case in ("plain", "grading LUT", "double vision with blur", "aberration"):
            shown, expected = (run(ours, get_post_constants(POST_CASES[case]), POST_TEXTURES | {4: Sampler(point=True), (1, 4): Texture(image)}, get_settings(ours, HDRTonemap=tonemap)) for image in (negative, black))
            check(f"Tonemap {tonemap}, {case}: a negative scene is black", np.array_equal(shown, expected), f"largest difference {np.abs(shown - expected).max():.1e}")


# ---- The final pass ----

def make_gui():
    gui = blocks(1.0, 1.0)
    gui[..., 3] = np.round(gui[..., 3] * 3) / 3
    gui[..., :3] *= gui[..., 3:]
    return gui


FINAL_TEXTURES = {2: Sampler(wrap=True), 3: Sampler(), 4: Sampler(point=True), (1, 1): Texture(noise()), (1, 2): Texture(noise()), (1, 4): Texture(make_gui())}
NO_GUI = {(1, 4): constant(0)}
CANVAS = noise(1.39)
CANVAS[..., 3] = 1
FINAL_PARMS = {"offset": [0, 0, 1 / WIDTH, 1 / HEIGHT], "position": [0, 0, 1 / WIDTH, 1 / HEIGHT], "image": [WIDTH, HEIGHT, 0, 0], "parms": [0, 0.7, 1, 0], "vhs2": [2, 0, 0, 0], "vhs0": [0.6, 0, 0.3, 0], "random": [70345, 1678, 0, 0], "target": [0, 0, 1, 1],
               "flags": 0, "intensity": 0.8, "strength": 0.9, "contrast": 0.5, "brightness": 0.6, "gamma": 0.8333}


def get_final_constants(rendermode=0, forcesubpixel=0, **changes):
    values = FINAL_PARMS | changes
    assert set(values) == set(FINAL_PARMS)
    view = pack([[0] * 4] * 3) + bytes(4 * 25) + np.uint32(rendermode).tobytes() + pack([forcesubpixel, 0])
    return {0: view, 1: bytes(1024), (1, 0): b"".join(pack(value) for value in values.values()) + bytes(8)}


def undo_slider(color, white=1):
    """Takes the brightness slider's default, always on Luma's image, off it again. "white": what the slider leaves alone."""
    color = np.maximum(color, 0).astype(float) / white
    return np.where(color < 1, color ** 1.2, color) * white


FINAL_CASES = {
    "plain": {}, "gamma 1": {"gamma": 1}, "gamma 1.3": {"gamma": 1.3}, "sharpened": {"parms": [0, 0, 2, 0]}, "softened": {"parms": [0, 0, 0.3, 0]}, "grain": {"parms": [0, 0, 1, 0.33]}, "no grain in still shots": {"parms": [0, 0, 1, 0.33], "forcesubpixel": 1},
    "from a smaller canvas": {"image": [WIDTH // 2, HEIGHT // 2, 0, 0], "parms": [0, 0, 2, 0]},
    **{f"render mode {mode}": {"rendermode": mode} for mode in (3, 5, 6, 7, 8)}, "render mode 5, stripes": {"rendermode": 5, "vhs0": [0.6, 1, 0.3, 0], "vhs2": [3, 0, 0, 0]},
    **{f"color blind mode {mode}": {"parms": [mode, 0, 1, 0]} for mode in (1, 2, 3, 4)}, "color blind mode 1, more contrast": {"parms": [1, 0, 1, 0], "contrast": 1, "brightness": 0.3},
    "all": {"rendermode": 5, "parms": [2, 0, 2, 0.1]},
}


def check_final_vanilla(ours, games, case):
    constants = get_final_constants(**FINAL_CASES[case])
    canvas = CANVAS[::2, ::2] if "smaller" in case else CANVAS
    textures = FINAL_TEXTURES | {(1, 3): Texture(canvas)}
    marked = canvas * F32([1, 1, 1, MARKER])
    parms = FINAL_CASES[case].get("parms", FINAL_PARMS["parms"])
    unsharpened = get_final_constants(**FINAL_CASES[case] | {"gamma": 1 / 1.2, "parms": [*parms[:2], 1, parms[3]]})  # On Luma's canvas the game's sharpening does nothing
    for game_hash, game in games.items():
        reference = np.nan_to_num(run(game, constants, textures)).clip(0, 1)  # As the 8 bit swapchain
        default = np.nan_to_num(run(game, get_final_constants(**FINAL_CASES[case] | {"gamma": 1 / 1.2}), textures)).clip(0, 1)  # Luma's image stays at the brightness slider's default
        for text, settings, image in (("vanilla", {"HDRTonemap": 0, "RCASSharpness": 1}, canvas), ("vanilla in SDR", {"HDRTonemap": 0, "mode": SDR, "RCASSharpness": 1}, canvas), ("HDR, the game's canvas", {"Dithering": 0, "RCASSharpness": 1}, canvas), ("HDR, Luma's canvas within 1", {"Dithering": 0}, np.minimum(marked, [1, 1, 1, 2]).astype(F32))):
            result = run(ours, constants, textures | {(1, 3): Texture(image)}, get_settings(ours, **settings))
            if "Luma's" in text:  # What the game clips along the way isn't here: only where nothing is
                if "color blind" in case or case == "all" or "render mode" in case:
                    continue
                # Its canvas is clipped before
                expected = np.nan_to_num(run(game, unsharpened, textures | {(1, 3): Texture(np.minimum(canvas, 1))})).clip(0, 1)
            else:
                expected = default if "HDR" in text else reference
            seen = expected[:, :3].max(1) < 0.999 if "HDR" in text else np.ones(COUNT, bool)
            error = np.abs(result - expected)[seen].max()
            check(f"Final {game_hash} {text}, {case}", np.isfinite(result).all() and error < 2e-4 and np.ptp(expected[:, :3]) > 0.1, f"largest difference {error:.1e} in {seen.mean():.0%}")


def sharpen(canvas, sharpness, peak):
    """RCAS, and how much it may go past each pixel's neighborhood. Height x width x 3, in doubles."""
    center = canvas / peak
    padded = np.pad(center, ((1, 1), (1, 1), (0, 0)), "edge")
    ring = np.stack([padded[:-2, 1:-1], padded[2:, 1:-1], padded[1:-1, :-2], padded[1:-1, 2:]])
    low, high = ring.min(0), ring.max(0)
    weights = [0.5, 1, 0.5]
    with np.errstate(all="ignore"):
        darker = np.clip((center @ weights) / np.maximum((ring @ weights).min(0), 1e-6), 0, 1)[..., None]  # FSR 1.2's: less, where the center is darker than all around it
        brighter = np.nan_to_num((1 - high) / (4 - 4 * low), nan=0.25)
        room = np.minimum(np.nan_to_num(low / (4 * high)), brighter).min(-1, keepdims=True).clip(0, 0.1875)  # Until a channel would reach 0 or the peak
        weight = np.minimum(np.nan_to_num(low / (4 * high)) * darker, brighter).min(-1, keepdims=True).clip(0, 0.1875) * sharpness
    allowed = 4 * room * sharpness / (1 - 4 * room * sharpness) * (np.maximum(high, center) - np.minimum(low, center))
    return (center - ring.sum(0) * weight) / (1 - 4 * weight) * peak, (np.minimum(low, center) - allowed) * peak, (np.maximum(high, center) + allowed) * peak


def scale_up(canvas):
    """Twice as large, filtered"""
    height, width = canvas.shape[:2]
    y, x = (np.clip((np.arange(size * 2) + 0.5) / 2 - 0.5, 0, size - 1) for size in (height, width))
    y0, x0 = np.minimum(y.astype(int), height - 2), np.minimum(x.astype(int), width - 2)
    fy, fx = (y - y0)[:, None, None], (x - x0)[None, :, None]
    return (canvas[y0][:, x0] * (1 - fx) + canvas[y0][:, x0 + 1] * fx) * (1 - fy) + (canvas[y0 + 1][:, x0] * (1 - fx) + canvas[y0 + 1][:, x0 + 1] * fx) * fy


def check_final_sharpening(ours):
    """RCAS on Luma's canvas, in place of the game's sharpening"""
    random = np.random.default_rng(13)
    canvas = np.kron(0.2 + 0.5 * random.random((HEIGHT // 4, WIDTH // 4, 3)), np.ones((4, 4, 1))) + 0.05 * random.random((HEIGHT, WIDTH, 3))
    lights = np.kron(random.random((HEIGHT // 4, WIDTH // 4, 1)) < 0.2, np.ones((4, 4, 1), bool))
    canvas = np.where(lights, canvas * 2.4, canvas)
    canvas[::9, ::7] = 0
    for name, peak_nits, white, ui, settings in (("1000 nits", 1000, GAME_WHITE, GAME_WHITE, {}), ("300 nits", 300, GAME_WHITE, GAME_WHITE, {"peak": 300}), ("300 nits, game 120 and UI 203", 300, 120, 203, {"peak": 300, "white": 120, "ui": 203}),
                                                 ("1000 nits, game 300 and UI 100", 1000, 300, 100, {"white": 300, "ui": 100}), ("SDR", GAME_WHITE, GAME_WHITE, GAME_WHITE, {"mode": SDR})):
        peak, scene_white = (peak_nits / white) ** (1 / 2.2), (white / ui) ** (1 / 2.2)
        image = np.minimum(canvas, peak).astype(F32)
        show = lambda picture, sharpening, sharpness: undo_slider(run(ours, get_final_constants(parms=[0, 0, sharpening, 0]), FINAL_TEXTURES | NO_GUI | {(1, 3): Texture(np.concatenate([picture, np.full((*picture.shape[:2], 1), MARKER, F32)], 2))}, get_settings(ours, Dithering=0, RCASSharpness=sharpness, **settings))[:, :3].reshape(HEIGHT, WIDTH, 3) / scene_white)
        error = max(np.abs(show(image, sharpening, 0) - image).max() for sharpening in (0.3, 1, 2))
        check(f"RCAS, {name}: 0 leaves the canvas alone, whatever the game's sharpening", error < 2e-4, f"off by {error:.1e}")
        for sharpness in (0.5, 1):
            shown = show(image, 2, sharpness)
            expected, low, high = sharpen(image.astype(float), sharpness, peak)
            error = np.abs(shown - np.clip(expected, 0, peak)).max()
            change = np.abs(shown - image).max()
            check(f"RCAS, {name}, {sharpness}: as calculated apart", error < 5e-4 and change > 0.05, f"off by {error:.1e}, changes up to {change:.2f}")
            past = max((low - shown).max(), (shown - high).max())
            check(f"RCAS, {name}, {sharpness}: within what it may add to each neighborhood, and the peak", past < 2e-4 and shown.max() <= peak + 1e-4, f"past it by {past:.1e}, up to {shown.max():.3f} of {peak:.3f}")
            small = image[::2, ::2]
            error = np.abs(show(small, 2, sharpness) - np.clip(scale_up(sharpen(small.astype(float), sharpness, peak)[0]), 0, peak)).max()
            check(f"RCAS, {name}, {sharpness}: a smaller canvas is sharpened on its own pixels, then scaled", error < 5e-4, f"off by {error:.1e}")
    picture = np.minimum(canvas, 1.5)
    marked = lambda pixels: {(1, 3): Texture(np.concatenate([pixels, np.full((HEIGHT, WIDTH, 1), MARKER)], 2).astype(F32))}
    for case, changes in FINAL_CASES.items():
        if "rendermode" in changes or "color blind" in case:
            shown, expected, plain = (run(ours, get_final_constants(**changes), FINAL_TEXTURES | marked(pixels), get_settings(ours, peak=10000, Dithering=0, RCASSharpness=sharpness))[:, :3]
                                      for pixels, sharpness in ((picture, 1), (sharpen(picture, 1, (10000 / GAME_WHITE) ** (1 / 2.2))[0], 0), (picture, 0)))
            error, change = np.abs(shown - expected).max(), np.abs(shown - plain).max()
            check(f"RCAS, {case}: the same as of a canvas sharpened before", error < 1e-3 and change > 0.02, f"off by {error:.1e}, changes up to {change:.2f}")
    flat = undo_slider(run(ours, get_final_constants(), FINAL_TEXTURES | NO_GUI | {(1, 3): constant(1.2, 0.4, 0, MARKER)}, get_settings(ours, Dithering=0, RCASSharpness=1))[:, :3])
    check("RCAS: a flat picture stays as it is", np.abs(flat - [1.2, 0.4, 0]).max() < 1e-4)


# ---- The screenshots ----

def take_screenshot(shader, image, size, settings=None):
    """The codes of the first "size" pixels, height x width x RGB, and what the shader left untouched"""
    texels = np.full(COUNT, 0x12345678, np.uint32)
    shader.run(COUNT, {0: bytes(4096), 1: bytes(4096), (1, 0): np.uint32([*size, 0, 0]).tobytes(), (1, 2): texels} | (settings or {}), {(1, 1): Texture(image)}, PIXELS)
    width, height = size
    taken = texels[:width * height].reshape(height, width)
    return np.stack([taken >> shift & 255 for shift in (16, 8, 0)], -1).astype(int), (taken >> 24 == 255).all() and (texels[width * height:] == 0x12345678).all()


def check_screenshot(ours, games, final, game_finals):
    size = (WIDTH - 5, HEIGHT - 3)
    image = blocks(2.5, 1.5)
    cut = lambda picture: picture[:size[1], :size[0], :3].astype(float)
    codes = np.round(image * 255) / 255
    constants, textures = get_final_constants(), FINAL_TEXTURES | NO_GUI | {(1, 3): Texture(CANVAS)}
    show = lambda shader, settings: run(shader, constants, textures, settings).reshape(HEIGHT, WIDTH, 4)
    for game_hash, game in games.items():
        reference, whole = take_screenshot(game, np.minimum(codes, 1), size)  # Of the game's own picture, in its 8 bit swapchain
        pictures = [take_screenshot(game, np.round(np.nan_to_num(show(other, {})).clip(0, 1) * 255) / 255, size)[0] for other in game_finals.values()]
        for name, white, ui, changes in (("HDRTonemap 0", 203, 203, {"HDRTonemap": 0}), ("HDRTonemap 0, game 120 and UI 203", 120, 203, {"HDRTonemap": 0}), ("HDRTonemap 0, game 300 and UI 100", 300, 100, {"HDRTonemap": 0}), ("SDR", 80, 80, {"mode": SDR}), ("HDRTonemap 0 in SDR", 80, 80, {"mode": SDR, "HDRTonemap": 0})):
            settings = {"white": white, "ui": ui} | changes
            taken, right = take_screenshot(ours, (codes * (white / ui) ** (1 / 2.2)).astype(np.float16), size, get_settings(ours, **settings))
            check(f"Screenshot {game_hash}, {name}: the game's, of its own picture", whole and right and (taken == reference).all() and np.ptp(reference) > 200, f"off by up to {np.abs(taken - reference).max()}")
            if changes.get("HDRTonemap") == 0:
                taken = take_screenshot(ours, show(final, get_settings(final, **settings)).astype(np.float16), size, get_settings(ours, **settings))[0]
                off = [np.abs(taken - picture) for picture in pictures]
                check(f"Screenshot {game_hash}, {name}: after the final pass, the game's after its own", all(o.max() <= 1 and (o == 0).mean() > 0.9 for o in off), f"off by up to {max(o.max() for o in off)}, the same in {min((o == 0).mean() for o in off):.1%}")
    for peak_nits, white, ui in ((1000, 203, 203), (1000, 120, 203), (450, 300, 100), (203, 203, 203), (300, 300, 100)):
        text, settings = f"Screenshot, {peak_nits} nits, game {white} and UI {ui}", get_settings(ours, peak=peak_nits, white=white, ui=ui)
        scene_white, highest = (white / ui) ** (1 / 2.2), max(peak_nits / ui, 1) ** (1 / 2.2)
        peak = max(highest / scene_white, 1)
        shown = np.minimum(image * F32(scene_white), highest).astype(F32)
        taken, right = take_screenshot(ours, shown, size, settings)
        code = cut(shown) / scene_white
        largest = code.max(-1, keepdims=True)
        above = np.maximum(largest - 0.8, 0) / 0.2
        rolled = np.where(largest > 0.8, 0.8 + 0.2 * np.minimum(above / (1 + above * (1 - 0.2 / max(peak - 0.8, 0.2))), 1), largest)
        expected = code * rolled / np.maximum(largest, 1e-9)
        error = np.abs(taken - expected * 255).max()
        check(f"{text}: the scene's white at 1, rolled off from 0.8", right and error < 0.52, f"off by {error:.2f} of 255")
        below = largest[..., 0] <= 0.79
        error = np.abs(taken - code * 255)[below].max()
        check(f"{text}: the codes up to 0.8 stay", below.mean() > 0.02 and error < 0.52, f"off by {error:.2f} of 255 in {below.mean():.0%}")
        ramp = np.repeat(np.linspace(0, highest, COUNT, dtype=F32).reshape(HEIGHT, WIDTH, 1), 4, 2)
        taken = take_screenshot(ours, ramp, (WIDTH, HEIGHT), settings)[0][..., 0].ravel()
        check(f"{text}: monotonic, up to 255 at the peak", (np.diff(taken) >= 0).all() and taken[-1] >= 254 and (taken == 255).mean() < 0.08, f"{taken[-1]} at the peak, {(taken == 255).mean():.1%} at 255")
    broken = image.copy()
    broken[::3, ::5, 0], broken[1::3, ::4, 1], broken[2::3, ::7, :3] = np.nan, np.inf, -5
    taken, right = take_screenshot(ours, broken, size, get_settings(ours))
    check("Screenshot: NaN, Inf and negative input changes no other pixel", right and (taken == take_screenshot(ours, np.nan_to_num(broken, nan=0, posinf=0), size, get_settings(ours))[0])[~np.isinf(cut(broken)).any(-1)].all())


def check_hudless(hudless, final, case):
    """The image without the UI, for frame generation: the final pass' to the bit wherever there is no UI"""
    changes = FINAL_CASES[case] | {"target": [8, 24, 1, 4]}
    constants = get_final_constants(**changes)
    image = CANVAS[::2, ::2] if "smaller" in case else CANVAS
    gui = make_gui()
    gui[:, :WIDTH // 2] = 0
    covered = gui.any(-1).ravel()
    same = beside = hidden = placed = True
    least, runs = 1, 0
    for settings in ({}, {"RCASSharpness": 1, "white": 120, "ui": 203}, {"RCASSharpness": 0.5, "white": 300, "ui": 100, "peak": 450}, {"HDRTonemap": 0}, {"HDRTonemap": 0, "white": 120, "ui": 203}, {"mode": SDR, "RCASSharpness": 1}, {"mode": SDR, "HDRTonemap": 0}):
        for dithering, alpha, scale in ((1, 1, 1), (1, MARKER, 1.8), (0, MARKER, 1.8)):
            values = settings | {"Dithering": dithering, "FrameIndex": 3}
            canvas = Texture(image * F32([scale, scale, scale, alpha]))
            shown = run(hudless, {OWN_CBUFFER: constants[0] + constants[1, 0]}, {0: canvas, OWN_SAMPLER: Sampler(), OWN_SAMPLER + 1: Sampler(point=True)}, get_settings(hudless, **values))
            present = lambda texture, **more: run(final, constants, FINAL_TEXTURES | {(1, 3): canvas, (1, 4): texture}, get_settings(final, **values, **more))
            same &= np.array_equal(shown, present(constant(0))) and np.ptp(shown[:, :3]) > 0.1
            placed &= np.array_equal(hudless.texel, final.texel) and final.texel.min(1).tolist() == [8, 6]
            different = (shown != present(Texture(gui))).any(-1)
            beside &= not different[~covered].any()
            if alpha == MARKER and not settings:  # The others clip at white, where UI over it can change nothing
                least = min(least, different[covered].mean())
            hidden &= np.array_equal(shown, present(Texture(gui), HideGameplayUI=1))
            runs += 1
    check(f"Hudless, {case}: the final pass with an empty UI, to the bit", same, f"{runs} runs")
    check(f"Hudless, {case}: the final pass beside the UI to the bit, another image where it is", beside and least > 0.99, f"at least {least:.1%} of the UI's pixels differ")
    check(f"Hudless, {case}: the final pass with a hidden UI, to the bit", hidden)
    check(f"Hudless, {case}: each pixel where the final pass writes it", placed)


def check_ui_alpha(ui_alpha, final, case):
    """0 where the final pass shows no UI, and nowhere that it changes the image. In 8 bits, as the target has."""
    constants = get_final_constants(**FINAL_CASES[case] | {"target": [8, 24, 1, 4]})
    image = CANVAS[::2, ::2] if "smaller" in case else CANVAS
    gui = make_gui()
    gui[:, :WIDTH // 4] = 0
    light = gui[:, WIDTH // 4:WIDTH // 2]  # Added alone, its first rows as little as there is
    light[..., 3] = 0
    light[:8] = [1 / 255, 0, 0, 0]
    light[8:16] = [0, 0, 1 / 255, 0]
    gui[-8:, -8:] = [0, 0, 0, 1]  # Black
    gui[-16:-8, -8:] = [0, 0, 0, 1 / 255]
    gui = (np.round(gui * 255) / 255).astype(F32)
    if "smaller" in case:  # Than the output too
        gui = gui[::2, ::2]
    codes = np.round((gui if "smaller" not in case else gui.repeat(2, 0).repeat(2, 1)).reshape(-1, 4) * 255)
    covered = codes.any(-1)
    exact = beside = hidden = placed = True
    least, runs = 1, 0
    for settings in ({}, {"white": 300, "ui": 100, "peak": 450}, {"HDRTonemap": 0}, {"mode": SDR}, {"mode": SDR, "HDRTonemap": 0}, {"mode": 2}):
        for alpha, scale in ((1, 1), (MARKER, 1.8)):
            canvas = Texture(image * F32([scale, scale, scale, alpha]))
            present = lambda texture, **more: run(final, constants, FINAL_TEXTURES | {(1, 3): canvas, (1, 4): texture}, get_settings(final, **settings, **more))
            show = lambda **more: np.round(run(ui_alpha, {OWN_CBUFFER: constants[0] + constants[1, 0]}, {0: Texture(gui), OWN_SAMPLER: Sampler(), OWN_SAMPLER + 1: Sampler(point=True)}, get_settings(ui_alpha, **settings, **more))[:, 0] * 255)
            without, shown = present(constant(0)), show()
            placed &= np.array_equal(ui_alpha.texel, final.texel)
            expected = codes[:, 3] if settings.get("mode", HDR) == SDR else codes.max(-1)
            exact &= np.array_equal(shown, np.where(covered, np.maximum(expected, 1), 0))
            different = (without != present(Texture(gui))).any(-1)
            beside &= not different[shown == 0].any() and np.array_equal(shown > 0, covered)
            if alpha == MARKER and not settings:  # Not where the image is clipped: at the peak, or at 0, which the color blind modes go below
                least = min(least, different[((codes[:, :3] > 0) & (without[:, :3] > 0) & (without[:, :3] < without[:, :3].max() * 0.999)).any(-1)].mean())
            hidden &= not show(HideGameplayUI=1).any() and np.array_equal(without, present(Texture(gui), HideGameplayUI=1))
            runs += 1
    check(f"UI alpha, {case}: 0 exactly where the final pass has no UI, which equals the image without it there", beside and least > 0.999, f"{runs} runs, at least {least:.1%} of the UI's light differs where nothing is clipped")
    check(f"UI alpha, {case}: the UI's alpha, in HDR its brightest code if that's more, 1 / 255 at least", exact)
    check(f"UI alpha, {case}: 0 everywhere with a hidden UI, as the final pass has it", hidden)
    check(f"UI alpha, {case}: each pixel where the final pass writes it", placed)


def check_own_interface(name, hudless, final, sampler):
    """What Main.cpp gives them: the canvas or the UI, and the first 160 bytes of each of the final pass' buffers as one"""
    found, theirs = hudless.bindings(), final.bindings()
    buffer = found.pop((0, OWN_CBUFFER), None)
    others = {key: value[0] if isinstance(value, tuple) else value for key, value in found.items() if key != SETTINGS}
    check(f"{name}: both buffers as one, 160 bytes each", buffer == ("buffer", *theirs[0, 0][1:], *(160 + offset for offset in theirs[1, 0][1:])) and max(theirs[0, 0][1:]) < 160 and max(theirs[1, 0][1:]) < 160, str(buffer))
    check(f"{name}: no other binding than one image, its sampler and the target", others == {(0, 0): "image", (0, sampler): "sampler", (0, OWN_UAV): "storage image"} and hudless.local_size == final.local_size, str(others))


def check_final_display(ours):
    marked = CANVAS * F32([1.3, 1.3, 1.3, MARKER])
    textures = FINAL_TEXTURES | {(1, 3): Texture(marked)}
    plain = get_final_constants()
    result = undo_slider(run(ours, plain, textures | NO_GUI, get_settings(ours, Dithering=0))[:, :3])
    check("Final, HDR: Luma's canvas isn't clipped", np.abs(result - marked[..., :3].reshape(-1, 3)).max() < 1e-4 and result.max() > 1.5)
    for white, ui in ((120.0, 203.0), (300.0, 100.0)):
        scene = undo_slider(run(ours, plain, textures | NO_GUI, get_settings(ours, white=white, ui=ui, Dithering=0))[:, :3], (white / ui) ** (1 / 2.2))
        # What the composition shows: code^2.2 * UI Paper White
        check(f"Final, game {white:.0f} and UI {ui:.0f} nits: the scene's brightness", np.abs(scene ** 2.2 * ui - np.minimum(marked[..., :3].reshape(-1, 3).astype(float) ** 2.2 * white, 1000)).max() < 0.5)
        slider = run(ours, get_final_constants(gamma=1.3), textures | NO_GUI, get_settings(ours, white=white, ui=ui, peak=10000, Dithering=0))[:, :3]
        code = marked[..., :3].reshape(-1, 3).astype(float)
        check(f"Final, game {white:.0f} and UI {ui:.0f} nits: the brightness slider's default around the scene's white, wherever it is", np.abs(slider - np.where(code < 1, code ** (1 / 1.2), code) * (white / ui) ** (1 / 2.2)).max() < 1e-3)
        slider = run(ours, get_final_constants(), textures | NO_GUI, get_settings(ours, HDRTonemap=0, white=white, ui=ui, peak=10000, Dithering=0))[:, :3]
        check(f"Final, game {white:.0f} and UI {ui:.0f} nits, vanilla: the brightness slider around the scene's white", np.abs(slider - code.clip(0, 1) ** 0.8333 * (white / ui) ** (1 / 2.2)).max() < 1e-3)
        full = undo_slider(run(ours, plain, textures | {(1, 4): constant(0.5, 0.25, 0.75, 1)}, get_settings(ours, white=white, ui=ui, Dithering=0))[:, :3])
        check(f"Final, game {white:.0f} and UI {ui:.0f} nits: the UI's brightness", np.abs(full - [0.5, 0.25, 0.75]).max() < 1e-4)
    ramp = np.ones((HEIGHT, WIDTH, 4), F32) * F32(MARKER)
    ramp[..., :3] = np.linspace(0, 2, COUNT).reshape(HEIGHT, WIDTH, 1)
    code = ramp[..., 0].ravel().astype(float)
    for gamma in (1 / 1.5, 1 / 1.2, 1.3):
        for text, mode in (("HDR", {}), ("SDR", {"mode": SDR})):
            lifted = run(ours, get_final_constants(gamma=gamma), {**textures, **NO_GUI, 3: Sampler(point=True), (1, 3): Texture(ramp)}, get_settings(ours, Dithering=0, **mode))[:, 0]
            expected = np.minimum(np.where(code < 1, code ** (1 / 1.2), code), 1 if mode else 9)
            check(f"Final, {text}: the image of the default, without a step at white, with the brightness slider at {1 / gamma:.2f}", np.abs(lifted - expected).max() < 1e-4 and np.diff(lifted).min() >= 0 and np.diff(lifted)[code[1:] > 0.1].max() < 1.5 * np.diff(code).max())
    peak = (1000 / GAME_WHITE) ** (1 / 2.2)
    broken = marked.copy()
    broken[::3, ::5, 0], broken[1::3, ::4, 1], broken[2::3, ::7, :3], broken[4::9, 1::6, :3] = np.nan, np.inf, -5, 1e30
    for case, changes in FINAL_CASES.items():
        for name, image in (("", marked), (", a broken canvas", broken)):
            result = run(ours, get_final_constants(**changes), textures | {(1, 3): Texture(image)}, get_settings(ours, Dithering=1, FrameIndex=3))
            sharpened = run(ours, get_final_constants(**changes), textures | {(1, 3): Texture(image)}, get_settings(ours, Dithering=1, FrameIndex=3, RCASSharpness=1))
            for text, output in (("", result), (", RCAS", sharpened)):
                check(f"Final, HDR, {case}{name}{text}: finite, within the peak", np.isfinite(output).all() and output.min() >= 0 and output.max() <= peak + 1e-4, f"{output.min():.3f} to {output.max():.3f}")
    gray = {(1, 3): Texture(ramp)}  # On a saturated color a step of PQ is a larger one of the canvas
    clean, dithered = (run(ours, plain, textures | NO_GUI | gray, get_settings(ours, Dithering=on, FrameIndex=3))[:, :3] for on in (0, 1))
    difference = np.abs(dithered / np.maximum(clean, 1e-3) - 1)[clean.min(1) > 0.2]  # A step of PQ is about 1% of the light, 0.5% of the code
    check("Final, HDR: the dither is small", 0 < difference.max() < 0.012, f"{difference.max():.2%}")
    hidden = undo_slider(run(ours, plain, textures, get_settings(ours, HideGameplayUI=1, Dithering=0))[:, :3])
    check("Final: Hide Gameplay UI", np.abs(hidden - marked[..., :3].reshape(-1, 3)).max() < 1e-4)
    black = {(1, 3): constant(0), (1, 4): Texture(np.minimum(CANVAS, 1))}
    values = dict(Dithering=0, IsVideo=1, HideGameplayUI=1, VideoAutoHDRBoost=1)
    off, on = (undo_slider(run(ours, plain, textures | black, get_settings(ours, VideoAutoHDREnable=enable, white=120, ui=203, **values))[:, :3], (120 / 203) ** (1 / 2.2)) for enable in (0, 1))
    check("Final, a video: at the scene's white, never hidden", np.abs(off - np.minimum(CANVAS[..., :3], 1).reshape(-1, 3) * (120 / 203) ** (1 / 2.2)).max() < 1e-4)
    check("Final, a video: AutoHDR brightens its highlights", on.max() > off.max() * 1.05 and np.isfinite(on).all(), f"{off.max():.3f} to {on.max():.3f}")


# Each a fault that was easy to make: the file, what of it is replaced, and by what. Or more such pairs.
TONE, PASS, LAST, SHOT = "Includes/ToneCurve.hlsl", "PostProcess_0x0EBF1051_0x73C460A8.cs_5_0.hlsl", "Includes/FinalPass.hlsl", "Screenshot_0x61060496.cs_5_0.hlsl"
# ---- The videos ----

RED, BLUE = 0.299, 0.114  # BT.601's weights of R' and B' in Y'
VIDEO_WIDTH, VIDEO_HEIGHT = 48, 32
VIDEO_UV = [((columns.ravel() + 0.5) / WIDTH * 1.4 - 0.2).astype(F32), ((rows.ravel() + 0.5) / HEIGHT * 1.4 - 0.2).astype(F32), F32(0), F32(0)]  # Past the picture's edges too
VIDEO_TINT = [F32(0.9), F32(0.6), F32(0.35), F32(0.7)]
# The game's own decoding
GAME_MATRIX = np.array([[1.16412353515625, 1.595794677734375, 0], [1.16412353515625, -0.8134765625, -0.391448974609375], [1.16412353515625, 0, 2.017822265625]])
GAME_OFFSET = np.array([-0.870655059814453125, 0.529705047607421875, -1.081668853759765625])
VIDEO_CASES = {f"mode {mode}, {text}": {"mode": mode, "has_alpha": has_alpha} for mode in range(4) for has_alpha, text in ((0, "opaque"), (1, "with alpha"))}
VIDEO_CASES |= {"no tint": {"tint": [F32(1)] * 4}, "a bright tint": {"tint": [F32(2), F32(1.5), F32(3), F32(1.8)], "has_alpha": 1}, "UI at half": {"uimult": 0.5}, "transparent": {"tint": [F32(1), F32(1), F32(1), F32(0)]}}


def encode_video(rgb, limited=False):
    """BT.601's definition: Y', Cr, Cb as the planes have them"""
    luma = rgb @ [RED, 1 - RED - BLUE, BLUE]
    cr, cb = (rgb[..., 0] - luma) / (2 * (1 - RED)), (rgb[..., 2] - luma) / (2 * (1 - BLUE))
    return np.stack([(16 + 219 * luma) / 255, (128 + 224 * cr) / 255, (128 + 224 * cb) / 255] if limited else [luma, cr + 128 / 255, cb + 128 / 255], -1)


def decode_video(planes):
    """The other way around, in full range"""
    luma, cr, cb = planes[..., 0], planes[..., 1] - 128 / 255, planes[..., 2] - 128 / 255
    red, blue = luma + 2 * (1 - RED) * cr, luma + 2 * (1 - BLUE) * cb
    return np.stack([red, (luma - RED * red - BLUE * blue) / (1 - RED - BLUE), blue], -1)


def show_video(shader, planes, alpha, uv=VIDEO_UV, tint=VIDEO_TINT, mode=0, has_alpha=0, uimult=0.8):
    textures = {3: Sampler()} | {(2, i + 1): Texture(np.repeat(plane[..., None], 4, -1).astype(F32)) for i, plane in enumerate((*np.moveaxis(planes, -1, 0), alpha))}
    view, surface = np.full(92, 7, F32), np.full(16, 7, F32)  # What isn't read is 7
    view[90], surface[10:13] = uimult, [mode, 1.78, has_alpha]
    return shader.run(COUNT, {0: view.tobytes(), 1: bytes(1024), (1, 0): bytes(64), (2, 0): surface.tobytes()}, textures, PIXELS, {0: tint, 2: uv})[0].astype(np.float64)


def check_video(ours, games, name):
    generator = np.random.default_rng(11)
    rgb = generator.random((VIDEO_HEIGHT, VIDEO_WIDTH, 3))
    alpha = generator.random((VIDEO_HEIGHT, VIDEO_WIDTH))
    check(f"{name}: no setting changes it, HDR Tonemap neither", SETTINGS not in ours.bindings())
    # Planes that the game's decoding turns into the colors that ours makes of the right ones: everything else has to be the same
    game_planes = (rgb - GAME_OFFSET) @ np.linalg.inv(GAME_MATRIX).T
    for text, case in VIDEO_CASES.items():
        result = show_video(ours, encode_video(rgb), alpha, **case)
        for game_hash, game in games.items():
            reference = show_video(game, game_planes, alpha, **case)
            error = np.abs(result - reference).max()
            limited = show_video(ours, game_planes, alpha, **case | {"has_alpha": -1 - case.get("has_alpha", 0)})  # As Main.cpp marks it
            check(f"{name} {game_hash}, {text}, in limited range: the game's", np.abs(limited - reference).max() < 1e-5, f"largest difference {np.abs(limited - reference).max():.1e}")
            check(f"{name} {game_hash}, {text}: the game's but for the decoding", error < 1e-5 and (np.ptp(reference[:, :3]) > 0.1 or text == "transparent"), f"largest difference {error:.1e}")
    # Each texel by itself, over black
    x, y = np.meshgrid((np.arange(VIDEO_WIDTH) + 0.5) / VIDEO_WIDTH, (np.arange(VIDEO_HEIGHT) + 0.5) / VIDEO_HEIGHT)
    fill = lambda value: np.resize(value.ravel(), COUNT)
    plain = {"uv": [fill(x).astype(F32), fill(y).astype(F32), F32(0), F32(0)], "tint": [F32(1)] * 4, "uimult": 1}
    get_texels = lambda shader, planes: show_video(shader, planes, alpha, **plain)[:VIDEO_WIDTH * VIDEO_HEIGHT, :3].reshape(VIDEO_HEIGHT, VIDEO_WIDTH, 3)
    codes = np.round(encode_video(rgb) * 255) / 255
    error = np.abs(get_texels(ours, codes) - np.clip(decode_video(codes), 0, 1)).max()
    check(f"{name}: BT.601 in full range", error < 1e-5, f"largest difference {error:.1e}")
    codes = generator.integers(0, 256, (VIDEO_HEIGHT, VIDEO_WIDTH, 3)) / 255
    error = np.abs(get_texels(ours, codes) - np.clip(decode_video(codes), 0, 1)).max()
    check(f"{name}: any codes, clipped", error < 1e-5, f"largest difference {error:.1e}")
    ramp = np.resize(np.arange(256) / 255, (VIDEO_HEIGHT, VIDEO_WIDTH))
    gray = get_texels(ours, np.stack([ramp, np.full_like(ramp, 128 / 255), np.full_like(ramp, 128 / 255)], -1))
    check(f"{name}: grays keep their codes, 0 to 255", np.abs(gray - ramp[..., None]).max() < 1e-6)
    # Why the videos in limited range get its decoding
    for game_hash, game in games.items():
        error = np.abs(np.clip(get_texels(game, encode_video(rgb, limited=True)), 0, 1) - rgb).max()
        check(f"{name} {game_hash}: the game's is BT.601 in limited range", error < 1.5 / 255,  # Its offsets are rounded
              f"largest difference {error * 255:.2f} codes")


PLANES = os.path.join("Includes", "Video.hlsl")
VIDEOS = os.path.join(Native.LUMA2, "Source", "Games", "DOOM Eternal")
EXECUTABLES = ("DOOMEternalx64vk.exe", os.path.join("doomSandBox", "DOOMSandBox64vk.exe"))
READ = "if (const std::optional<VideoFrame> read = ReadVideoFrame(video, frame))"
VIDEO_FILE, ADDITIVE_FILE = "Video_0xE67752B1.ps_5_0.hlsl", "VideoAdditive_0xB07C082A.ps_5_0.hlsl"
MUTATIONS = {
    "gain left out": (TONE, "color *= GetHighlightGain(c);", ""),
    "pivot always at mid gray": (TONE, "return min(max(root, MidGray), 1.0);", "return MidGray;"),
    "a pivot of its own for each curve's scale": (TONE, "return min(max(root, MidGray), 1.0);", "return ToneCurveScale > 2.4 ? 0.5 : min(max(root, MidGray), 1.0);"),
    "Blowout the other way around": (TONE, "color, blowout);", "color, 1.0 - blowout);"),
    "Blowout that dims colorful lights": (TONE, "color *= luminance / max(GetLuminance(color, CS_BT709), FLT_MIN);", ""),
    "display map left out": (TONE, "color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, 0.0, 0.0);", ""),
    "bloom at the undistorted uv": (PASS, "BloomMap.SampleLevel(LinearClampSampler, sceneUV", "BloomMap.SampleLevel(LinearClampSampler, uv"),
    "packed colors reversed": (PASS, "uint4(24, 16, 8, 0)", "uint4(0, 8, 16, 24)"),
    "a mask after the list's end": (PASS, "ended = ended || GetFlags", "ended = GetFlags"),
    "the ping's neighbor on the wrong side": (PASS, "(1.0 - 2.0 * float2(pixel & 1)) * PositionToViewTexture.zw", "PositionToViewTexture.zw"),
    "the ping's grid twice as large": (PASS, "static const float CellSize = 0.25;", "static const float CellSize = 0.5;"),
    "the canvas isn't marked": (PASS, "isExtended ? EXTENDED_CANVAS_ALPHA : 1.0", "1.0"),
    "dust that doesn't repeat": (PASS, "BloomDustMap.SampleLevel(LinearRepeatSampler", "BloomDustMap.SampleLevel(LinearClampSampler"),
    "the LUT's nodes blended without the encoding": (PASS, "sqrt(sqrt(max(0.0, ColorGradingLUT.Load(int4(node, 0)).rgb)))", "ColorGradingLUT.Load(int4(node, 0)).rgb", "graded *= graded;", "", "return graded * graded;", "return graded;"),
    "the game's noise in Luma's read of the LUT": (PASS, "return InterpolateColorGradingLUT(color);", "return InterpolateColorGradingLUT(100.0 * pow(max(0.0, sqrt(sqrt(max(0.0, color) / 100.0)) + (frac(BlueNoise.Load(int3(pixel & 511, 0)).x + float(uint(FrameNumber.x) % 8) * 1.618034) - 0.5) / 255.0), 4.0));"),
    "the LUT's tetrahedron by the smallest fraction": (PASS, "step(fraction.yzx, fraction)", "step(fraction, fraction.yzx)"),
    "Luma's read of the LUT in the vanilla picture": (PASS, "[branch] if (TONEMAP_TYPE >= 1)", "[branch] if (TONEMAP_TYPE >= 0)"),
    "LMS matrix transposed": (LAST, "const float3 lms = mul(RGBToLMS, color);", "const float3 lms = mul(color, RGBToLMS);"),
    "sharpening against itself": (LAST, "lerp(SampleLowPass(canvasUV), scene,", "lerp(scene, SampleLowPass(canvasUV),"),
    "the game's canvas isn't clipped": (LAST, "isExtended ? max(0.0, scene) : saturate(scene)", "max(0.0, scene)"),
    "infinite light left infinite": (PASS, "color = color > 1e6 ? 1e6 : color;", ""),
    "infinite light limited for the LUT alone": (PASS, "color = color > 1e6 ? 1e6 : color;", "", "color = lerp(color, ApplyColorGradingLUT", "color = lerp(color > 1e6 ? 1e6 : color, ApplyColorGradingLUT", "const bool isExtended = TONEMAP_TYPE >= 1;", "color = min(color, 1e6); const bool isExtended = TONEMAP_TYPE >= 1;"),
    "NaN as bright light": (PASS, "color = color > 1e6 ? 1e6 : color;", "color = min(color, 1e6);", "max(0.0, ViewColorMap.SampleLevel(LinearClampSampler, uv, 0.0).rgb)", "ViewColorMap.SampleLevel(LinearClampSampler, uv, 0.0).rgb"),  # Either one is enough
    "a negative scene": (PASS, "max(0.0, ViewColorMap.SampleLevel(LinearClampSampler, uv, 0.0).rgb)", "ViewColorMap.SampleLevel(LinearClampSampler, uv, 0.0).rgb"),
    "Contrast and Saturation swapped": (TONE, "LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation,", "LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.Contrast,"),
    "Contrast ignored": (TONE, "LumaSettings.GameSettings.Contrast,", "1.0,"),
    "Saturation ignored": (TONE, "LumaSettings.GameSettings.Saturation,", "1.0,"),
    "negative nodes of the LUT": (PASS, "sqrt(sqrt(max(0.0, ColorGradingLUT.Load(int4(node, 0)).rgb)))", "sqrt(sqrt(abs(ColorGradingLUT.Load(int4(node, 0)).rgb)))"),
    "the fade left out of Luma's picture": (PASS, "saturate(FadeColor.w)", "TONEMAP_TYPE >= 1 ? 0.0 : saturate(FadeColor.w)"),
    "the game's sharpening on Luma's canvas": (LAST, "else if (UpsampleParms.z != 1.0)", "if (UpsampleParms.z != 1.0)"),
    "RCAS with a peak of 1": (LAST, "max(GetGammaCanvasPeak(LumaSettings.GamePaperWhiteNits), 1.0);", "1.0;"),
    "RCAS with the UI's peak": (LAST, "max(GetGammaCanvasPeak(LumaSettings.GamePaperWhiteNits), 1.0);", "max(GetGammaCanvasPeak(LumaSettings.UIPaperWhiteNits), 1.0);"),
    "RCAS left out of the render modes": (LAST, "if (LumaSettings.GameSettings.RCASSharpness > 0.0)", "if (LumaSettings.GameSettings.RCASSharpness > 0.0 && RenderMode < 5)"),
    "RCAS left out of the color blind modes": (LAST, "if (LumaSettings.GameSettings.RCASSharpness > 0.0)", "if (LumaSettings.GameSettings.RCASSharpness > 0.0 && UpsampleParms.x <= 0.0)"),
    "RCAS at the output's uv": (LAST, "SampleSharpenedCanvas(canvasUV,", "SampleSharpenedCanvas(uv,"),
    "RCAS on the vanilla canvas": (LAST, "[branch] if (isExtended)", "[branch] if (isExtended || LumaSettings.GameSettings.RCASSharpness > 0.0)"),
    "RCAS without a filter for a smaller canvas": (LAST, "< 1.0 / 256.0", "< 1.0"),
    "RCAS half a pixel off": (LAST, "const float2 position = uv * size - 0.5;", "const float2 position = uv * size;"),
    "a screenshot at the UI's white": (SHOT, "const float sceneWhite = GetSceneWhite();", "const float sceneWhite = 1.0;"),
    "a vanilla screenshot at the UI's white": (SHOT, "const float sceneWhite = GetSceneWhite();", "const float sceneWhite = TONEMAP_TYPE >= 1 ? GetSceneWhite() : 1.0;"),
    "a screenshot cut to whole codes": (SHOT, "* 255.0 + 0.5", "* 255.0"),
    "a screenshot that clips the highlights": (SHOT, "highest > ShoulderStart ?", "highest > FLT_MAX ?"),
    "a screenshot that rolls off each channel": (SHOT, "color * (Reinhard::ReinhardAdvanced(highest, ShoulderStart, peak).x / highest)", "Reinhard::ReinhardAdvanced(color, ShoulderStart, peak)"),
    "the vanilla picture's screenshot rolled off": (SHOT, "TONEMAP_TYPE >= 1 && LumaSettings.DisplayMode == 1", "true"),
    "a video in limited range": (PLANES, "luma = planes.x;", "luma = (planes.x - 16.0 / 255.0) * (255.0 / 219.0);", "1.402 * cr", "1.596 * cr", "0.344136 * cb - 0.714136 * cr", "0.391762 * cb - 0.812968 * cr", "1.772 * cb", "2.017232 * cb"),
    "a video's luma alone in limited range": (PLANES, "luma = planes.x;", "luma = (planes.x - 16.0 / 255.0) * (255.0 / 219.0);"),
    "a video by BT.709": (PLANES, "1.402 * cr", "1.5748 * cr", "0.344136 * cb - 0.714136 * cr", "0.187324 * cb - 0.468124 * cr", "1.772 * cb", "1.8556 * cb"),
    "a video's chroma around 0.5": (PLANES, "planes.y - 128.0 / 255.0", "planes.y - 0.5", "planes.z - 128.0 / 255.0", "planes.z - 0.5"),
    "a video's Cb and Cr swapped": (PLANES, "CrPlane : register(t2,", "CrPlane : register(t3,", "CbPlane : register(t3,", "CbPlane : register(t2,"),
    "a video that isn't clipped": (PLANES, "return saturate(float3(", "return (float3("),
    "a video without its tint": (PLANES, "color * tint.rgb * UIMult", "color * UIMult"),
    "a video without the UI's brightness": (PLANES, "color * tint.rgb * UIMult", "color * tint.rgb"),
    "a video without its alpha": (VIDEO_FILE, "color.a = saturate(color.a);", "color.a = 1.0;"),
    "a video without its alpha plane": (PLANES, "BinkHasAlpha > 0.0", "BinkHasAlpha > 1.0"),
    "a limited range video without its alpha plane": (PLANES, "BinkHasAlpha == -2.0", "BinkHasAlpha == -3.0"),
    "a limited range video with an alpha plane it doesn't have": (PLANES, "BinkHasAlpha == -2.0", "BinkHasAlpha < 0.0"),
    "a limited range video decoded as full": (PLANES, "if (BinkHasAlpha < 0.0)", "if (BinkHasAlpha < -5.0)"),
    "a limited range video by rounded numbers": (PLANES, "0.870655059814453125", "0.8742"),
    "a video that isn't multiplied by its alpha": (VIDEO_FILE, "color.rgb *= color.a;", ""),
    "a video's alpha that isn't clipped": (VIDEO_FILE, "saturate(color.a)", "color.a"),
    "an added video with an alpha": (ADDITIVE_FILE, "0.0001)", "1.0)"),
    "a video's border left out": (PLANES, "BinkFullscreenMode >= 2.0", "BinkFullscreenMode >= 9.0"),
    "a video's border in mode 1": (PLANES, "BinkFullscreenMode >= 2.0", "BinkFullscreenMode >= 1.0"),
    "a video's border that isn't transparent": (PLANES, "BinkFullscreenMode == 3.0", "BinkFullscreenMode == 9.0"),
    "the brightness slider in Luma's image": (LAST, "TONEMAP_TYPE >= 1 ? 1.0 / 1.2 : Gamma;", "Gamma;"),
    "no brightness slider in the vanilla image": (LAST, "TONEMAP_TYPE >= 1 ? 1.0 / 1.2 : Gamma;", "1.0 / 1.2;"),
    "the slider's default moves highlights": (LAST, "isExtended && color >= 1.0 ? color : pow", "pow"),
    "the brightness slider at the UI's white": (LAST, "const float white = lerp(sceneWhite, guiWhite, gui.a);", "const float white = 1.0;"),
}


def in_hudless(old, new):
    """The shared code, changed in the image without the UI alone"""
    return LAST, old, f"\n#if HUDLESS\n{new}\n#else\n{old}\n#endif\n"


HUDLESS_MUTATIONS = {
    "the image without the UI with another dither": in_hudless("ApplyOutputDithering(color, uv, true,", "ApplyOutputDithering(color, uv + 0.25, true,"),
    "the image without the UI without grain": in_hudless("if (UpsampleParms.w > 0.0 && ForceSubpixelOffset == 0.0)", "if (false)"),
    "the image without the UI with grain in still shots": in_hudless("if (UpsampleParms.w > 0.0 && ForceSubpixelOffset == 0.0)", "if (UpsampleParms.w > 0.0)"),
    "the image without the UI at the UI's white": in_hudless("const float sceneWhite = GetSceneWhite();", "const float sceneWhite = 1.0;"),
    "the image without the UI without RCAS": in_hudless("[branch] if (LumaSettings.GameSettings.RCASSharpness > 0.0)", "[branch] if (false)"),
    "the image without the UI with the brightness slider": in_hudless("TONEMAP_TYPE >= 1 ? 1.0 / 1.2 : Gamma;", "Gamma;"),
    "the image without the UI without the color blind modes": in_hudless("if (UpsampleParms.x > 0.0)", "if (false)"),
    "the image without the UI with a part of it": in_hudless("float4 gui = 0.0;", "float4 gui = float4(0.0, 0.0, 0.0, 1.0 / 255.0);"),
    "the image without the UI with its constants a row off": in_hudless("float4 UpsampleSourceOffset;", "float4 Unused; float4 UpsampleSourceOffset;"),
    "the image without the UI from the nearest pixels": in_hudless("SamplerState LinearClampSampler : register(s0);", "SamplerState LinearClampSampler : register(s1);"),
    "the image without the UI a pixel off": (HUDLESS_FILE, "FinalPass(id)", "FinalPass(id + uint3(1, 0, 0))"),
    "the image without the UI without the target's offset": (HUDLESS_FILE, "Target[GetTargetPixel(id)] = float4(FinalPass(id)", "Target[id.xy] = float4(FinalPass(id)"),
}

UI_ALPHA_MUTATIONS = {
    "the UI's alpha without light that is added": (HUDLESS_FILE, "alpha = max(alpha, max3(gui.rgb));", ""),
    "the UI's alpha of one color": (HUDLESS_FILE, "max3(gui.rgb)", "gui.r"),
    "the UI's alpha of linear light": (HUDLESS_FILE, "max3(gui.rgb)", "gamma_sRGB_to_linear(max3(gui.rgb).xxx, GCT_NONE).x"),
    "the UI's alpha in SDR as in HDR": (HUDLESS_FILE, "if (LumaSettings.DisplayMode != 0)", ""),
    "the UI's alpha in SDR in HDR as in SDR": (HUDLESS_FILE, "LumaSettings.DisplayMode != 0", "LumaSettings.DisplayMode == 1"),
    "the UI's alpha without a least": (HUDLESS_FILE, "max(gui.a, 1.0 / 255.0)", "gui.a"),
    "the UI's alpha where there is none": (HUDLESS_FILE, "any(gui > 0.0) ? alpha : 0.0", "alpha"),
    "the UI's alpha not where it only adds light": (HUDLESS_FILE, "any(gui > 0.0)", "gui.a > 0.0"),
    "the UI's alpha not where it's black": (HUDLESS_FILE, "any(gui > 0.0)", "any(gui.rgb > 0.0)"),
    "the UI's alpha a pixel off": (HUDLESS_FILE, "SampleGui(GetOutputUV(id), false)", "SampleGui(GetOutputUV(id + uint3(1, 0, 0)), false)"),
    "the UI's alpha without the target's offset": (HUDLESS_FILE, "AlphaTarget[GetTargetPixel(id)]", "AlphaTarget[id.xy]"),
    "the UI's alpha of a hidden UI": in_hudless("LumaSettings.GameSettings.HideGameplayUI > 0.5 && !isVideo", "false"),
    "the UI's alpha between its pixels": in_hudless("return GuiMap.SampleLevel(NearestClampSampler, uv, 0.0);", "return GuiMap.SampleLevel(LinearClampSampler, uv, 0.0);"),
}

# Of Videos.hpp
VIDEOS_MUTATIONS = {
    "the pattern": ("0x48, 0x8B, 0xEA", "0x48, 0x8B, 0xEB"),
    "a lock of another instruction": ("LOCK_OFFSET = 0x33", "LOCK_OFFSET = 0x38"),
    "any function as the one that enters the lock": ("ScanForPattern(std::span(base + enter, Patterns::ENTER.size()), std::span(Patterns::ENTER)).empty()", "ScanForPattern(std::span(base + enter, 1), std::span(Patterns::ENTER).first(1)).empty()"),
    "an unaligned lock": ("lock % alignof(CRITICAL_SECTION) != 0 || ", ""),
    "a lock anywhere": ("!is_in(lock, sizeof(CRITICAL_SECTION), IMAGE_SCN_MEM_WRITE) || ", ""),
    "the Bink handle read without the lock": (READ, "LeaveCriticalSection(&engine_lock);\n      " + READ, "      LeaveCriticalSection(&engine_lock);\n      return result;", "      return result;"),
    "the lock never given back": ("      LeaveCriticalSection(&engine_lock);\n", ""),
    "the Bink handle's offset": ("BINK = 0x48", "BINK = 0x50"),
    "the plane's offset": ("LUMA_PLANE = 0x8", "LUMA_PLANE = 0x10"),
    "the image's offset": ("IMAGE = 0xE8", "IMAGE = 0xE0"),
    "the matrix' offset": ("LUMA_SCALE = 0x90", "LUMA_SCALE = 0x94"),
    "full range as limited": ("> 1.1f", "> 0.9f"),
    "any larger scale as limited": ("< 1.2f", "< 9.f"),
    "a repeated plane that pushes others out": ("*place = video.luma_plane;", "*place = 0;", "std::rotate(planes.begin(), place, place + 1);", "std::rotate(planes.begin(), planes.end() - 1, planes.end());\n      planes[0] = video.luma_plane;"),
    "a repeated plane that keeps its age": ("std::rotate(planes.begin(), place, place + 1);", ""),
    "a free place left alone": ("place = std::ranges::find(planes, uint64_t());", "place = planes.end();"),
    "a full range plane kept": ("            *place = 0;", "            *place = video.luma_plane;"),
    "a mark without the alpha": ("has_alpha > 0.f ? -2.f : -1.f", "-1.f"),
    "a mark in another constant": ("(*constants)[12]", "(*constants)[11]"),
}


def check_videos_code(output, executables, text=None):
    """Videos.hpp, or with the mutation of that name"""
    source = os.path.join(HERE, "VideosCheck.cpp")
    if text:
        output = os.path.join(output, f"videos{list(VIDEOS_MUTATIONS).index(text)}")
        os.mkdir(output)
        source = shutil.copy(source, output)
        with open(os.path.join(VIDEOS, "Videos.hpp"), encoding="utf-8") as header:
            code = header.read()
        for old, new in zip(VIDEOS_MUTATIONS[text][::2], VIDEOS_MUTATIONS[text][1::2]):
            assert code.count(old) == 1, (text, old)
            code = code.replace(old, new)
        with open(os.path.join(output, "Videos.hpp"), "w", encoding="utf-8") as header:  # Next to the source, so before the game's
            header.write(code)
    failed, printed = Native.run(output, [source, os.path.join(Native.LUMA2, "Source", "Core", "System", "MemoryScan.cpp")], *executables, game=os.path.basename(VIDEOS))
    if failed is None:
        check(f"VideosCheck.cpp builds without warnings{', ' + text if text else ''}", False, printed)
        return
    lines = [line for line in printed.splitlines() if line[:4] in ("ok  ", "FAIL")]
    for line in lines:
        check("Videos.hpp: " + line[5:], line.startswith("ok"))
    check("Videos.hpp: all of its checks ran", failed == sum(line.startswith("FAIL") for line in lines), f"exit code {failed}")


def run_check(function, arguments):
    function(*arguments)
    taken, results[:] = results[:], []
    return taken


def check_all(pool, ours, games, shared_final=None):
    """Of the shaders that are in ours"""
    post, final, shots = ours.get(POST), ours.get(FINAL), ours.get(SHOTS)
    jobs = [(check_post_vanilla, (post, games[POST], case)) for case in POST_CASES]
    jobs += [(check_post_display_effects, (post, case)) for case in POST_CASES]
    jobs += [(check_display, (post, name, curve)) for name, curve in (("The menu's curve", MENU), ("The level's curve", LEVEL), ("Another game's curve", OTHER_GAME), ("A long toe", LONG_TOE))]
    jobs += [(check_infinite_light, (post, games[POST])), (check_contrast_and_saturation, (post,)), (check_final_sharpening, (final,)), (check_screenshot, (shots, games[SHOTS], final or shared_final, games[FINAL]))]
    jobs += [(check_moving_curve, (post,)), (check_post_settings, (post, games[POST])), (check_post_broken_input, (post,)), (check_post_negative_scene, (post,)), (check_grading_lut, (post,)), (check_final_display, (final,))]
    jobs += [(check_final_vanilla, (final, games[FINAL], case)) for case in FINAL_CASES]
    for name, function, sampler in ((HUDLESS, check_hudless, OWN_SAMPLER), (UI_ALPHA, check_ui_alpha, OWN_SAMPLER + 1)):
        if name in ours:
            jobs += [(function, (ours[name], final or shared_final, case)) for case in FINAL_CASES] + [(check_own_interface, (name, ours[name], final or shared_final, sampler))]
    jobs += [(check_video, (ours.get(name), games[name], name)) for name in (VIDEO, ADDITIVE)]
    jobs = [job for job in reversed(jobs) if job[1][0]]  # The long ones first
    for taken in pool.map(run_check, *zip(*jobs)):
        results.extend(taken)


def take_failures(verbose):
    taken, results[:] = results[:], []
    for passed, name, detail in taken:
        if not passed or verbose:
            print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
    return len(taken), [name for passed, name, _ in taken if not passed]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("spirv")
    parser.add_argument("--mutations", action="store_true")
    parser.add_argument("--game", help="the game's folder, for the code that finds the videos' range in its executables")
    parser.add_argument("--quiet", action="store_true", help="only what fails")
    arguments = parser.parse_args()
    with tempfile.TemporaryDirectory() as output, concurrent.futures.ProcessPoolExecutor(8) as pool:
        games = {name: {game_hash: flatten(os.path.join(arguments.spirv, f"{game_hash}.{STAGES[name]}.spv"), os.path.join(output, game_hash)) for game_hash in hashes} for name, hashes in SHADERS.items()}
        ours = compile_ours(GAME, output)
        for name, shaders in games.items():
            for game_hash, game in shaders.items():
                check_interface(name, ours[name], game, game_hash)
        executables = []
        for name in EXECUTABLES:
            path = os.path.join(arguments.game or "", name)
            if arguments.game and os.path.isfile(path):
                executables.append(path)
            else:
                print(f"skipped: Videos.hpp in {name}, which isn't there (--game)")
        check_videos_code(output, executables)
        check_all(pool, ours, games)
        count, failures = take_failures(not arguments.quiet)
        print(f"{count} checks, {len(failures)} failures")
        if arguments.mutations and not failures:
            for text, (file, *replaced) in (MUTATIONS | HUDLESS_MUTATIONS | UI_ALPHA_MUTATIONS).items():
                folder = os.path.join(output, "mutated")
                shutil.copytree(GAME, folder, dirs_exist_ok=True)
                with open(os.path.join(GAME, file), encoding="utf-8") as source:
                    code = source.read()
                for old, new in zip(replaced[::2], replaced[1::2]):
                    assert code.count(old) == 1, text
                    code = code.replace(old, new)
                with open(os.path.join(folder, file), "w", encoding="utf-8") as target:
                    target.write(code)
                name = file.split("_")[0]
                names = [HUDLESS] if text in HUDLESS_MUTATIONS else [UI_ALPHA] if text in UI_ALPHA_MUTATIONS else [name] if name in SHADERS else {PLANES: [VIDEO, ADDITIVE], LAST: [FINAL], TONE: [POST]}[file]
                check_all(pool, compile_ours(folder, output, ((0, 0),), names), games, ours[FINAL])
                caught = [name for passed, name, _ in results if not passed]
                results.clear()
                print(f"{'ok  ' if caught else 'FAIL'} mutation, {text}: {len(caught)} checks fail{', first: ' + caught[0] if caught else ''}")
                failures += [] if caught else [text]
            # Without the executables nothing tells these
            texts = [text for text in VIDEOS_MUTATIONS if executables or text not in list(VIDEOS_MUTATIONS)[:5]]
            for text, taken in zip(texts, pool.map(run_check, *zip(*((check_videos_code, (output, executables, text)) for text in texts)))):
                caught = [name for passed, name, _ in taken if not passed]
                built = not any("builds without" in name for name in caught)
                print(f"{'ok  ' if caught and built else 'FAIL'} mutation of Videos.hpp, {text}: {len(caught)} checks fail{', first: ' + caught[0] if caught else ''}")
                failures += [] if caught and built else [text]
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
