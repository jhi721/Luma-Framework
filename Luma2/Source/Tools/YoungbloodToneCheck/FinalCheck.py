"""Wolfenstein: Youngblood: Luma's final pass and the UI that shows the last image against the game's own SPIR-V, on the CPU (see
../DoomToneCheck/Spirv.py). No game and no GPU.

    python FinalCheck.py <folder of the game's "<hash>.<stage>.spv"> [--shaders <another folder of the mod's shaders>]

VULKAN_SDK: for dxc and the SPIR-V tools."""
import argparse
import os
import re
import subprocess
import sys
import tempfile
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Spirv

F32 = np.float32
Texture = Spirv.Texture
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
TOOLS = os.path.join(os.environ["VULKAN_SDK"], "Bin")
SETTINGS = (7, 13)
CBUFFER, SAMPLER, UAV = 48, 64, 96  # Where Core moves its own shaders' b0, s0 and u0 (Compiler::OWN_SPIRV_*_SHIFT)
SDR, HDR = 0, 1
GAMES = {"Final": "ps", "FinalCompute": "cs", "UIFrostedGlass": "ps", "UIGaussianBlur": "ps", "UIHorizontalBlur": "ps", "UIPostProcessedDepthCulled": "ps"}
# A release, a test and a development build's defines, and the last with DEVELOPMENT turned off in its overlay
BUILDS = [{"DEVELOPMENT": 0, "TEST": 0}, {"DEVELOPMENT": 0, "TEST": 1}, {"DEVELOPMENT": 1, "TEST": 1, "CPU_DEVELOPMENT": 1}, {"DEVELOPMENT": 0, "TEST": 0, "CPU_DEVELOPMENT": 1}]
WIDTH, HEIGHT = 96, 64
failures = []


def check(name, passed, detail=""):
    print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
    if not passed:
        failures.append(name)


# ---- Shaders ----

def tool(name, *arguments, **options):
    return subprocess.run([os.path.join(TOOLS, name + ".exe"), *arguments], capture_output=True, text=True, **options)


def flatten(source, output):
    """The game's own, without its functions and loops"""
    text = tool("spirv-dis", source, check=True).stdout
    text = re.sub(r"(OpLoopMerge \S+ \S+) None", r"\1 Unroll", text)  # The optimizer only unrolls what asks for it
    tool("spirv-as", "--target-env", "vulkan1.0", "--preserve-numeric-ids", "-o", output, input=text, check=True)
    tool("spirv-opt", "-O", "--loop-unroll", "-O", "--loop-unroll", "-O", output, "-o", output, check=True)
    return Spirv.Shader(output)


def load_all(folder, shaders, output):
    """Luma's shaders by name, and {name: {hash: the game's}}"""
    files = {file.split("_0x")[0]: file for file in os.listdir(shaders) if "_0x" in file}
    jobs = {}
    for name in [*GAMES, "Hudless"]:
        own = name == "Hudless"
        file = "Luma_Youngblood_Hudless.hlsl" if own else files[name]
        stage, entry = ("cs" if own else GAMES[name]), ("hudless_cs" if own else "main")
        shifts = ["-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", str(SAMPLER), "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"] if own else []
        for i, build in enumerate(BUILDS):
            defines = {"_VULKAN": 1, **{f"LUMA_{buffer}_CB_INDEX": f"b{slot}, space7" for buffer, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))}, **build}
            path = os.path.join(output, name + str(i))
            command = [os.path.join(TOOLS, "dxc.exe"), "-T", stage + "_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-WX", *shifts, "-I", shaders, "-I", CORE]
            command += [argument for key, value in defines.items() for argument in ("-D", f"{key}={value}")] + [os.path.join(shaders, file), "-Fo", path]
            jobs[name, i] = path, subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    broken = []
    for (name, i), (path, job) in jobs.items():
        messages = job.communicate()[0]
        if job.returncode == 0:
            messages = tool("spirv-val", "--target-env", "vulkan1.0", path).stderr
        if job.returncode != 0 or messages:
            broken.append(f"{name} {BUILDS[i]}: {messages[:600]}")
    check(f"{len(jobs)} shaders compile without warnings and are valid", not broken, "\n".join(broken))
    if broken:
        sys.exit(1)
    ours = {name: Spirv.Shader(os.path.join(output, name + "0")) for name in [*GAMES, "Hudless"]}
    # The numbers don't depend on the build
    builds = {name: {open(os.path.join(output, f"{name}{i}"), "rb").read() for i in range(len(BUILDS))} for name in ours}
    print("     " + ", ".join(f"{name}: {len(codes)} different of {len(BUILDS)} builds" for name, codes in builds.items()))
    games = {name: {code: flatten(os.path.join(folder, f"{code}.{stage}.spv"), os.path.join(output, code)) for code in re.findall("_0x([0-9A-F]{8})", files[name])} for name, stage in GAMES.items()}
    return ours, games


def check_interface(ours, games):
    for name, hashes in games.items():
        mine = ours[name].bindings()
        has_settings = mine.pop(SETTINGS, None) is not None
        for code, game in hashes.items():
            theirs, wrong = game.bindings(), []
            for slot, kind in mine.items():
                is_buffer = isinstance(kind, tuple) and kind[0] == "buffer"
                fits = slot in theirs and (set(kind) <= set(theirs[slot]) if is_buffer else (kind[0] if isinstance(kind, tuple) else kind) == (theirs[slot][0] if isinstance(theirs[slot], tuple) else theirs[slot]))
                if not fits:
                    wrong.append(f"{slot} {kind} against {theirs.get(slot)}")
            same = set(mine) == set(theirs) and ours[name].local_size == game.local_size and all(ours[name].locations(storage) == game.locations(storage) for storage in (1, 3))
            check(f"{name} {code}: the game's bindings, offsets, inputs and outputs", has_settings and same and not wrong, "; ".join(wrong))


# ---- Inputs ----

random = np.random.default_rng(5)
Y, X = (axis.ravel() for axis in np.meshgrid(np.arange(HEIGHT), np.arange(WIDTH), indexing="ij"))
COUNT = len(X)


def noise(peak=1.0, height=HEIGHT, width=WIDTH):
    return (random.random((height, width, 4)) * peak).astype(F32)


def pack(*rows):
    return np.asarray(rows, F32).tobytes() + bytes(256)


def make_settings(shader, mode=HDR, peak=1000.0, game=203.0, ui=203.0, tonemap=1, **other):
    if mode == SDR:
        peak = game = ui = 80.0
    values = {"DisplayMode": mode, "PeakWhiteNits": peak, "GamePaperWhiteNits": game, "UIPaperWhiteNits": ui, "FrameIndex": 7}
    values |= {"PostProcessSpaceType": 0, "VanillaEncodingType": 1, "GammaCorrectionType": 1, "UIDrawType": 2}  # As in Main.cpp
    values |= {"HDRTonemap": tonemap, "Dithering": 0, "HideGameplayUI": 0, "VideoAutoHDREnable": 0, "VideoAutoHDRBoost": 0.5, "IsVideo": 0, "RCASSharpness": 0} | other
    return shader.pack(SETTINGS, values)


NO_ASPECT = (0, 0, 1, 1)


def final_rows(size=(WIDTH, HEIGHT), scale=(1, 1), blind=0, sharpening=1, grain=0, aberration=(0, 0), fade=0, gamma=1, offset=(0, 0, 1, 1), aspect=NO_ASPECT):
    """The final pass' two buffers. sharpening 1 is the image without its low pass: the game's own, which RCAS replaces, isn't compared."""
    width, height = size
    view = np.array([[*scale, 1 / scale[0], 1 / scale[1]], [blind, 0, sharpening, grain], [aberration[0], 0, 0, 0], [aberration[1], fade, 0, 0], [gamma, 0, 0, 0]], F32)
    instance = np.array([offset, [1 / width, 1 / height] * 2, [width, height, 1 / width, 1 / height], aspect, [0] * 4], F32)
    return view.tobytes(), instance[:4].tobytes() + np.array([345, 678, 0, 0], np.int32).tobytes()


def run_final(shader, rows, canvas, gui, settings=None, size=(WIDTH, HEIGHT)):
    y, x = (axis.ravel() for axis in np.meshgrid(np.arange(size[1]), np.arange(size[0]), indexing="ij"))
    is_compute = shader.local_size is not None
    position = [x.astype(np.uint32), y.astype(np.uint32), np.uint32(0)] if is_compute else [x.astype(F32) + F32(0.5), y.astype(F32) + F32(0.5), F32(0.5), F32(1)]
    buffers = {0: rows[0], (1, 0): rows[1]} | ({SETTINGS: settings} if settings else {})
    output = shader.run(len(x), buffers, {(1, 1): canvas, (1, 2): gui}, position)
    return (output["image"] if is_compute else output[0])[:, :3]


def run_hudless(shader, rows, canvas, settings):
    # As Main.cpp's DrawHudless: the two buffers as one
    output = shader.run(COUNT, {CBUFFER: rows[0] + rows[1], SETTINGS: settings}, {0: canvas, SAMPLER: None}, [X.astype(np.uint32), Y.astype(np.uint32), np.uint32(0)])
    return output["image"][:, :3]


def make_gui():
    """Premultiplied, with holes"""
    gui = noise()
    gui[..., 3] *= random.random((HEIGHT, WIDTH)) > 0.4
    gui[..., :3] *= gui[..., 3:]
    return gui


def compare(name, output, expected):
    # The largest leaves room for a sampling weight that rounds the other way, 1/256 of the range
    difference = np.abs(output.astype(np.float64) - expected)
    passed = np.isfinite(output).all() and np.isfinite(expected).all() and np.percentile(difference, 99) < 1e-5 and difference.max() < 8e-3
    check(name, passed, f"largest {np.nanmax(difference):.1e}, 99% below {np.nanpercentile(difference, 99):.1e}")


# ---- The final pass ----

BRANCHES = {
    "neutral": {},
    "scaled": {"scale": (0.75, 0.75)},
    "brightness up": {"gamma": 0.8},
    "brightness down": {"gamma": 1.3},
    "grain": {"grain": 0.05},
    "color blind 1": {"blind": 1},
    "color blind 2": {"blind": 2},
    "color blind 3": {"blind": 3},
    "aberration, 2D": {"aberration": (0.5, 0.85)},
    "aberration, 3D": {"aberration": (0.5, 0.6)},
    "aberration, most": {"aberration": (1, 0)},
    "bars at the sides": {"aspect": (-1 / 6, 0, 4 / 3, 1)},
    "bars above and below": {"aspect": (0, -0.125, 1, 1.25)},
    "bars, scaled": {"aspect": (-1 / 6, 0, 4 / 3, 1), "scale": (0.75, 0.75)},
    "a smaller view in the middle": {"offset": (-0.125, -0.25, 0.75, 0.5)},
    "a smaller view with bars": {"offset": (-0.125, -0.25, 0.75, 0.5), "aspect": (0, -0.0625, 1, 1.25)},
    "fade": {"fade": 0.4},
    "fade, color blind": {"fade": 0.4, "blind": 2},
    "black": {"fade": 1},
    "all": {"scale": (0.75, 0.75), "blind": 2, "grain": 0.05, "aberration": (0.5, 0.6), "aspect": (0, -0.125, 1, 1.25), "fade": 0.3, "gamma": 1.2},
}


def check_final_vanilla(ours, games, canvas, gui):
    images = Texture(canvas), Texture(gui)
    for name in ("Final", "FinalCompute"):
        shader = ours[name]
        neutral = None
        for branch, changes in BRANCHES.items():
            rows = final_rows(**changes)
            expected = [np.clip(run_final(game, rows, *images), 0, 1) for game in games[name].values()]
            outputs = [run_final(shader, rows, *images, make_settings(shader, mode=mode, tonemap=0)) for mode in (SDR, HDR)]
            # One paper white, and all in 0 to 1: the same with the HDR tonemap on. Its values above 1, from the color blind modes and the grain, are cut here as the display does.
            outputs += [np.clip(run_final(shader, rows, *images, make_settings(shader, mode=mode)), 0, 1) for mode in (SDR, HDR)]
            compare(f"{name}, {branch}: the game's", np.stack([output for output in outputs for _ in expected]), np.stack(expected * len(outputs)))
            neutral = expected[0] if neutral is None else neutral
            if branch != "neutral" and np.abs(expected[0] - neutral).max() < 0.02:
                check(f"{name}, {branch}: does something", False)


def check_final_whites(ours):
    hot = noise(1.8)
    hot[::5, ::5] = np.nan
    hot[1::5, ::5] = np.inf
    clean, gui, empty = noise(1.8), make_gui(), Texture(np.zeros((1, 1, 4), F32))
    for name in ("Final", "FinalCompute"):
        shader = ours[name]
        for ui in (100.0, 203.0, 400.0):
            run = lambda image, layer, rows, **values: run_final(shader, rows, Texture(image), layer, make_settings(shader, ui=ui, **values))
            output = run(hot, Texture(gui), final_rows(grain=0.05, gamma=1.2, aberration=(0.5, 0.6), fade=0.2), Dithering=1, RCASSharpness=1)
            limit = max(1, (1000 / ui) ** (1 / 2.2))
            check(f"{name}, UI {ui:.0f} nits: finite and within the peak, from NaN and infinity too", np.isfinite(output).all() and output.min() >= 0 and output.max() <= limit + 1e-3, f"{output.max():.3f} of {limit:.3f}")
            flat = run(np.full((1, 1, 4), 0.5, F32), empty, final_rows())
            check(f"{name}, UI {ui:.0f} nits: the scene at the game's paper white", np.abs(flat ** 2.2 * ui / (0.5 ** 2.2 * 203) - 1).max() < 5e-3, f"{flat.mean() ** 2.2 * ui:.1f} nits")
            whole, faded, black = (run(clean, Texture(gui), final_rows(fade=fade, aberration=(0.5, 0.6))) for fade in (0, 0.4, 1))
            below = whole < limit - 1e-3
            check(f"{name}, UI {ui:.0f} nits: the fade is one factor over the scene and the UI", np.abs(faded - whole * 0.6)[below].max() < 1e-5 and not black.any())
            hidden = run(clean, Texture(gui), final_rows(aberration=(1, 0)), HideGameplayUI=1)
            check(f"{name}, UI {ui:.0f} nits: Hide Gameplay UI, with the aberration on", np.array_equal(hidden, run(clean, empty, final_rows())))
        # RCAS keeps the bars black, and gives a scaled up image no steps of its texels
        for branch in ("bars at the sides", "a smaller view in the middle"):
            sharpened, plain = (run_final(shader, final_rows(**BRANCHES[branch]), Texture(np.full((HEIGHT, WIDTH, 4), 0.7, F32)), empty, make_settings(shader, RCASSharpness=sharpness)) for sharpness in (1, 0))
            check(f"{name}, {branch}, sharpened: black outside, the image inside", np.abs(sharpened - plain).max() < 1e-4 and 0.2 < (plain == 0).mean() < 0.7, f"{(plain == 0).mean():.0%} black")
        ramp = np.repeat(np.linspace(0.2, 0.8, WIDTH, dtype=F32)[None, :, None], 4, -1).repeat(HEIGHT, 0)
        rows = final_rows(aspect=(1 / 3, 1 / 3, 1 / 3, 1 / 3))  # 3 times as large
        line = run_final(shader, rows, Texture(ramp), empty, make_settings(shader, RCASSharpness=1)).reshape(HEIGHT, WIDTH, 3)[HEIGHT // 2, :, 1]
        lit = line[line > 0]
        check(f"{name}: a magnified image is filtered when it's sharpened", len(lit) > WIDTH // 2 and np.diff(lit).min() > 0, f"steps of {np.diff(lit).min():.1e} to {np.diff(lit).max():.1e}")
        # The game divides by the distance to the center, which the middle pixel of an odd size has none of
        size = (31, 21)
        layer = np.full((size[1], size[0], 4), 0.5, F32)
        layer[0, 0] = 0  # Where a tap that isn't a number would land
        for tonemap in (0, 1):
            output = run_final(shader, final_rows(size=size, aberration=(0.5, 0.6)), empty, Texture(layer), make_settings(shader, tonemap=tonemap), size)
            middle = output.reshape(size[1], size[0], 3)[size[1] // 2, size[0] // 2]
            check(f"{name}, HDR tonemap {tonemap}: the aberration in the middle pixel", np.isfinite(output).all() and np.abs(middle - 0.5).max() < 1e-3, str(np.round(middle, 3)))


def encode_pq(nits):
    x = (np.maximum(nits, 0) / 1e4) ** (2610 / 16384)
    return ((3424 / 4096 + 2413 / 128 * x) / (1 + 2392 / 128 * x)) ** (2523 / 32)


BT709_TO_BT2020 = np.array([[0.627404, 0.329283, 0.043313], [0.069097, 0.919540, 0.011362], [0.016391, 0.088013, 0.895595]])
DITHERED_COLORS = {"gray": (1, 1, 1), "skin": (1, 0.6, 0.4), "sky": (0.3, 0.5, 1), "red": (1, 0.1, 0.1), "green": (0.1, 1, 0.1), "blue": (0.1, 0.1, 1)}


def check_dither(ours):
    """GammaCanvas.hlsl's, which every game on a gamma canvas has: one step of the display's 10 bit PQ or 8 bit code"""
    deviation = 6 ** -0.5  # Of the sum of two uniform values, 1 step wide each
    empty = Texture(np.zeros((1, 1, 4), F32))
    for mode in (HDR, SDR):
        white = 203 if mode == HDR else 80
        for name, color in DITHERED_COLORS.items():
            sizes, errors, farthest = [], [], 0
            for nits in (0.05, 0.5, 5, 50, 500) if mode == HDR else (0.5, 5, 50):
                flat = np.append((np.array(color) * nits / white) ** (1 / 2.2), 1).astype(F32).reshape(1, 1, 4)
                plain, dithered = (run_final(ours["Final"], final_rows(), Texture(flat), empty, make_settings(ours["Final"], mode=mode, Dithering=dithering)).astype(np.float64) for dithering in (0, 1))
                to_code = (lambda x: encode_pq(x ** 2.2 @ BT709_TO_BT2020.T * white) * 1023) if mode == HDR else (lambda x: x * 255)
                truth, codes = to_code(plain), to_code(dithered)
                sizes.append((codes - truth).std(0) / deviation)
                errors.append(np.abs((np.round(codes) - truth).mean(0)).max())
                farthest = max(farthest, np.abs(codes - truth).max())
            sizes = np.array(sizes)
            check(f"Dither, {'HDR' if mode == HDR else 'SDR'}, {name}: one step of the display's code, and right on average", 0.82 < sizes.min() and sizes.max() < 1.12 and max(errors) < 0.05 and farthest < 1.2,
                  f"{sizes.min():.2f} to {sizes.max():.2f} of it, {farthest:.2f} at most, {max(errors):.3f} off on average after the rounding")


def check_final_video(ours, games):
    """A video is in the UI's layer, opaque"""
    video, black = noise(), Texture(np.zeros((1, 1, 4), F32))
    video[..., 3] = 1
    off, on = final_rows(), final_rows(aberration=(0.5, 0.6))
    for name in ("Final", "FinalCompute"):
        shader = ours[name]
        for rows, title in ((off, "a video"), (on, "a video with the aberration")):
            expected = np.stack([run_final(game, rows, black, Texture(video)) for game in games[name].values()])
            outputs = [run_final(shader, rows, black, Texture(video), make_settings(shader, IsVideo=1, **values)) for values in ({"mode": SDR, "VideoAutoHDREnable": 1}, {"tonemap": 0, "VideoAutoHDREnable": 1}, {}, {"VideoAutoHDREnable": 1, "VideoAutoHDRBoost": 0}, {"HideGameplayUI": 1})]
            compare(f"{name}, {title}: the game's in SDR and without AutoHDR", np.stack([output for output in outputs for _ in expected]), np.concatenate([expected] * len(outputs)))
        values = {"IsVideo": 1, "VideoAutoHDREnable": 1, "VideoAutoHDRBoost": 1, "ui": 100.0}
        for level in (0.5, 1.0):
            flat = np.full((1, 1, 4), level, F32)
            flat[..., 3] = 1
            plain, spread = (run_final(shader, rows, black, Texture(flat), make_settings(shader, **values)) for rows in (off, on))
            nits = plain.mean() ** 2.2 * 100
            check(f"{name}, a flat video of {level} with AutoHDR: the aberration leaves it", np.abs(plain - spread).max() < 1e-4 and (nits > 203 * 1.5 if level == 1 else abs(nits / (0.5 ** 2.2 * 203) - 1) < 0.35), f"{nits:.0f} nits")
        # AutoHDR within the taps: white up to 3/4 of the width, then black. A pixel's light is the white's times its taps' weights on that side.
        edge = 0.75
        sides = np.zeros((HEIGHT, WIDTH, 4), F32)
        sides[:, : int(WIDTH * edge), :3], sides[..., 3] = 1, 1
        plain, spread = (run_final(shader, rows, black, Texture(sides), make_settings(shader, **values)).astype(np.float64) for rows in (off, on))
        center = np.stack([(X + 0.5) / WIDTH, (Y + 0.5) / HEIGHT], -1) - 0.5
        shift = center[:, 0] * (1 - 0.5 ** 2) * 100 / WIDTH * np.linalg.norm(center, axis=-1) ** (1 / 0.4 - 1)
        taps = 0.5 + center[:, :1] + shift[:, None] * np.array([-1, -0.5, 0, 0.5, 1])
        weights = (taps < edge) @ np.array([[0.5, 0, 0], [0.3, 0.25, 0], [0.2, 0.5, 0.2], [0, 0.25, 0.3], [0, 0, 0.5]])
        light = ((plain.max() + 0.055) / 1.055) ** 2.4 * weights
        expected = np.where(light <= 0.0031308, light * 12.92, 1.055 * np.maximum(light, 1e-9) ** (1 / 2.4) - 0.055)
        clear = (np.abs(taps - edge) > 1 / WIDTH).all(-1)
        mixed = clear & ((weights > 0.01) & (weights < 0.99)).any(-1)
        largest = np.abs(spread - expected)[clear].max()
        check(f"{name}, a video with AutoHDR and the aberration: AutoHDR within the taps", largest < 2e-3 and mixed.sum() > 20, f"largest difference {largest:.1e}, {mixed.sum()} pixels of both sides")


def check_hudless(ours, canvas, gui):
    """The image without the UI, for frame generation: the presented one to the bit wherever there is no UI"""
    empty = Texture(np.zeros((1, 1, 4), F32))
    part = gui.copy()
    part[:, : WIDTH // 2] = 0
    bright = canvas * F32(1.8)
    same = beside = True
    runs = 0
    for branch, changes in BRANCHES.items():
        rows = final_rows(**changes)
        for settings in ({"game": 120.0, "Dithering": 1}, {"game": 300.0, "ui": 100.0, "RCASSharpness": 1}, {"mode": SDR, "Dithering": 1}, {"mode": SDR, "tonemap": 0}, {"HideGameplayUI": 1}):
            hudless = run_hudless(ours["Hudless"], rows, Texture(bright), make_settings(ours["Hudless"], **settings))
            for name in ("Final", "FinalCompute"):
                presented = run_final(ours[name], rows, Texture(bright), empty, make_settings(ours[name], **settings))
                same &= np.array_equal(hudless, presented)
                runs += 1
                if "aberration" not in changes:
                    with_ui = run_final(ours[name], rows, Texture(bright), Texture(part), make_settings(ours[name], **settings))
                    free = X < WIDTH // 2
                    beside &= np.array_equal(hudless[free], with_ui[free]) and (settings.get("HideGameplayUI", 0) == 1 or branch == "black" or not np.array_equal(hudless, with_ui))
    check("Hudless: the final pass with an empty UI to the bit, grain, dither, bars and fade included", same, f"{runs} runs")
    check("Hudless: the presented image to the bit beside the UI, another one in it", beside)
    kind = ours["Hudless"].bindings()
    check("Hudless: ten rows, as Main.cpp fills them", kind[0, CBUFFER] == ("buffer", *range(0, 160, 16)) and (0, 0) in kind and (0, UAV) in kind, str(kind[0, CBUFFER]))


# ---- The UI that shows the last image ----

def check_last_image_ui(ours, games, canvas):
    position = [X.astype(F32) + F32(0.5), Y.astype(F32) + F32(0.5), F32(0.5), F32(1)]
    mask = noise()
    uv = [random.random(COUNT, F32) for _ in range(4)]
    inputs = {2: uv, 0: [F32(0.9), F32(0.8), F32(0.7), F32(0.95)]}
    near = 0.5 / 0.1  # Linear depth
    depth = np.repeat((random.random((HEIGHT, WIDTH, 1)) * 0.2).astype(F32), 4, -1)
    projection = [0, 0, 0.0, near * 0.1]  # Half of the depths are nearer
    for name, last_image in (("UIFrostedGlass", (1, 2)), ("UIGaussianBlur", (1, 1)), ("UIHorizontalBlur", (1, 1)), ("UIPostProcessedDepthCulled", (1, 1))):
        shader, is_culled = ours[name], name == "UIPostProcessedDepthCulled"
        textures = {(1, 1): Texture(noise(), (True, True)), (2, 1): Texture(mask), 1: Texture(depth)}

        def view(scale, canvas_scale=None):
            rows = [canvas_scale or scale] * 2 + [1 / scale] * 2
            if is_culled:
                return pack(*[[0] * 4] * 4, rows, projection, [0.8, 0, 0, 0])
            return pack(*[[0] * 4] * 4, [1 / WIDTH, 1 / HEIGHT] * 2, rows)

        def draw(shader, buffer, blend, images=None, **values):
            buffers = {0: buffer, (2, 0): pack([blend, 0, 0, 0])} | ({SETTINGS: make_settings(shader, **values)} if shader is ours[name] else {})
            return shader.run(COUNT, buffers, textures | {last_image: Texture(canvas)} | (images or {}), position, inputs)[0]

        for blend in range(6):
            for code, game in games[name].items():
                expected = [draw(game, view(scale), blend) for scale in (1, 0.75)]
                outputs = [[draw(shader, view(scale), blend, **values) for scale in (1, 0.75)] for values in ({"mode": SDR, "tonemap": 0}, {"mode": SDR}, {})]
                compare(f"{name} {code}, blend mode {blend}: the game's", np.stack([image for images in outputs for image in images]), np.stack(expected * 3))
        # In nits, of the UI's white and of the scene's
        plain = draw(shader, view(1), 0)
        for white, interface in ((120.0, 203.0), (300.0, 100.0)):
            output = draw(shader, view(1), 0, game=white, ui=interface)
            scale = (white / interface) ** (1 / 2.2)
            if is_culled:
                alpha = plain[:, 3:] * F32(0.8)
                expected = np.minimum(np.divide(plain[:, :3], alpha, out=np.zeros_like(plain[:, :3]), where=alpha > 0) * scale, 1) * alpha
            else:
                expected = np.minimum(plain[:, :3] * scale, 1)
            check(f"{name}, game {white:.0f} and UI {interface:.0f} nits: the scene's brightness", np.abs(output[:, :3] - expected).max() < 1e-3 and np.array_equal(output[:, 3], plain[:, 3]))
        over = draw(shader, view(1), 3, {last_image: Texture(canvas * F32(3))})
        check(f"{name}: a canvas above 1 stays within its opacity", over[:, :3].max() <= 1 and (over[:, :3] <= over[:, 3:] + 1e-6).all())
        if is_culled:
            alpha = draw(shader, view(1), 0)[:, 3]
            check(f"{name}: the depth cuts part of it out", 0.3 < (alpha == 0).mean() < 0.7, f"{(alpha == 0).mean():.0%}")
            # After an upscaler: the canvas in its whole image, the depth in the corner of its own. As the game with a scale of 1 and an image of the corner alone.
            corner = depth[: HEIGHT // 2, : WIDTH // 2]
            rest = np.full_like(depth, 1e-4)  # Far
            rest[: HEIGHT // 2, : WIDTH // 2] = corner
            inside = (uv[0] < 1 - 1 / WIDTH) & (uv[1] < 1 - 1 / HEIGHT)  # Without the texels past the corner
            for game in games[name].values():
                expected = draw(game, view(1), 0, {1: Texture(corner)})
                compare(f"{name} after an upscaler: the canvas at the output's scale, the depth at the scene's", draw(shader, view(0.5, 1), 0, {1: Texture(rest)})[inside], expected[inside])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder")
    parser.add_argument("--shaders", default=os.path.join(LUMA2, "Resources", "Wolfenstein Youngblood", "Shaders"))
    arguments = parser.parse_args()
    started = time.perf_counter()
    with tempfile.TemporaryDirectory() as output:
        ours, games = load_all(arguments.folder, arguments.shaders, output)
    check_interface(ours, games)
    canvas, gui = noise(), make_gui()
    check_final_vanilla(ours, games, canvas, gui)
    check_final_whites(ours)
    check_dither(ours)
    check_final_video(ours, games)
    check_hudless(ours, canvas, gui)
    check_last_image_ui(ours, games, canvas)
    print(f"{len(failures)} failed, {time.perf_counter() - started:.1f} s")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
