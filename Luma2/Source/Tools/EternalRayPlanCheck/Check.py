"""DOOM Eternal: what Luma's changes of the ray traced reflections rest on, on the CPU. No game and no GPU.

    python Check.py <folder with the game's SPIR-V with names, <hash>.<stage>.spv> [--quiet] [--mutations]

RayPlanCheck.cpp has RayPlan.hpp, what the settings turn on. ReflectionSurface.hlsl, how the blur decodes a surface, is compiled as Core does for Vulkan, with
warnings as failures, and its SPIR-V run (DoomToneCheck's Spirv.py) against single functions of the game's shaders. Looks through all of the game's shaders for one
that reads the alpha of the reflections, where Luma keeps the rays' distances, and runs the whole composite with and without them. Main.cpp has to register the
textures and shaders that it uses. --mutations: faults put into all of it on purpose, each of which has to fail.
VULKAN_SDK: for dxc and the SPIR-V tools. Needs Visual Studio."""
import argparse
import collections
import concurrent.futures
import glob
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Native  # noqa: E402
import Spirv  # noqa: E402

F32 = np.float32
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "DOOM Eternal", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
INCLUDE = os.path.join("Includes", "ReflectionSurface.hlsl")
HEADER = os.path.join(LUMA2, "Source", "Games", "DOOM Eternal", "RayPlan.hpp")
MAIN = os.path.join(os.path.dirname(HEADER), "Main.cpp")
COMPOSITE = "E0BE29F7.cs"
SOURCES = {"viewdepthmap": 2, "viewspecularmap": 5, "viewnormalmap": 8, "reflectionsmaskmap": 9, "reflectionscompositemap": 10}  # The composite's
# What the include has, for the test alone
SURFACE = """#include "Includes/Common.hlsl"
#include "Includes/ReflectionSurface.hlsl"
Texture2D<float2> NormalMap : register(t0);
Texture2D<float> SmoothnessMap : register(t1);
RWTexture2D<float4> SurfaceOutput : register(u0);
RWTexture2D<float> SmoothnessOutput : register(u1);
[numthreads(8, 8, 1)] void surface_cs(uint3 id : SV_DispatchThreadID) {
   const int3 pixel = int3(id.xy, 0);
   const float smoothness = GetSmoothness(SmoothnessMap.Load(pixel));
   SurfaceOutput[id.xy] = float4(GetNormal(NormalMap.Load(pixel)), GetRoughness(smoothness));
   SmoothnessOutput[id.xy] = smoothness;
}
"""
# The game's functions by their ids: the normal's and the smoothness' decode, and the light of a lamp on a surface
NORMALS, SMOOTHNESSES = {COMPOSITE: 102, "54908FAA.rgen": 77}, {COMPOSITE: 106, "54908FAA.rgen": 81}
LIGHTING = "04B63CD4.ps", 101
UAV = 96  # Where Core moves u0 (Compiler::OWN_SPIRV_UAV_SHIFT)
NO_HIT = 65504
WIDTH, HEIGHT = 64, 40
COUNT = WIDTH * HEIGHT
results = []


def check(name, passed, detail=""):
    results.append((bool(passed), name, detail))


def tool(name, *arguments, **options):
    return subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", name + ".exe"), *arguments], capture_output=True, text=True, **options)


# ---- Shaders ----

def compile_surface(folder):
    """With the include that is in the folder, else the game's"""
    source, path = os.path.join(folder, "Surface.hlsl"), os.path.join(folder, "Surface")
    with open(source, "w", encoding="utf-8") as file:
        file.write(SURFACE)
    command = ["-T", "cs_6_0", "-E", "surface_cs", "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-WX", "-I", GAME, "-I", CORE, "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"]
    for define in ["_VULKAN=1", "_D3D11=0", "_D3D12=0", "DEVELOPMENT=0", "TEST=0"] + [f"LUMA_{name}_CB_INDEX=b{slot}, space7" for name, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]:
        command += ["-D", define]
    built = tool("dxc", *command, source, "-Fo", path)
    assert built.returncode == 0, (built.stdout + built.stderr)[:800]
    return Spirv.Shader(path)


def optimize(source, output):
    tool("spirv-opt", "--preserve-bindings", "-O", source, "-o", output, check=True)
    shader = Spirv.Shader(output)
    shader.member_names = collections.defaultdict(str, shader.member_names)  # The padding at a buffer's end has none
    return shader


class GameFunction:
    """One function of a game's shader, as a pixel shader of its own: its parameters, all pointers, come from the inputs, a boolean one is false"""

    def __init__(self, spirv, shader, function, output):
        lines = tool("spirv-dis", "--raw-id", "--no-header", "--no-indent", os.path.join(spirv, shader + ".spv"), check=True).stdout.splitlines()
        first = next(i for i, line in enumerate(lines) if " = OpFunction " in line)
        globals_, functions, current = lines[:first], {}, None
        for line in lines[first:]:
            if " = OpFunction " in line:
                current = functions.setdefault(line.split()[0], [])
            current.append(line)
        needed = [f"%{function}"]
        for name in needed:
            needed += [callee for line in functions[name] for callee in re.findall(r"OpFunctionCall %\d+ (%\d+)", line) if callee not in needed]
        body = [line for name in functions if name in needed for line in functions[name]]
        used = set(re.findall(r"%\d+", " ".join(body)))
        types = {line.split()[0]: line.split()[2:] for line in globals_ if " = OpType" in line}
        kept = [line for line in globals_ if not re.match(r"Op(EntryPoint|ExecutionMode|Name|MemberName|Source|String|ModuleProcessed)", line) and not (" = OpVariable " in line and line.split()[0] not in used)]
        defined = {line.split()[0] for line in kept + body if " = " in line}
        kept = [line for line in kept if not line.startswith("OpDecorate ") or line.split()[1] in defined]
        signature = functions[f"%{function}"]
        result = signature[0].split()[3]
        pointers = [line.split()[3] for line in signature if " = OpFunctionParameter " in line]
        declarations, main, arguments, interface, location = [], [], [], ["%luma_out"], 0
        for i, pointer in enumerate(pointers):
            kind = types[pointer][2]
            main.insert(0, f"%luma_v{i} = OpVariable {pointer} Function")
            arguments.append(f"%luma_v{i}")
            if types[kind][0] == "OpTypeBool":
                main.append(f"OpStore %luma_v{i} %luma_false")
                declarations.append(f"%luma_false = OpConstantFalse {kind}")
                continue
            declarations += [f"%luma_p{i} = OpTypePointer Input {kind}", f"%luma_i{i} = OpVariable %luma_p{i} Input"]
            main += [f"%luma_l{i} = OpLoad {kind} %luma_i{i}", f"OpStore %luma_v{i} %luma_l{i}"]
            kept.append(f"OpDecorate %luma_i{i} Location {location}")
            interface.append(f"%luma_i{i}")
            location += 1
        void, main_type = next(name for name, words in types.items() if words == ["OpTypeVoid"]), "%luma_main_type"
        existing = next((name for name, words in types.items() if words == ["OpTypeFunction", void]), None)
        declarations += [f"%luma_out_type = OpTypePointer Output {result}", "%luma_out = OpVariable %luma_out_type Output"] + ([] if existing else [f"{main_type} = OpTypeFunction {void}"])
        kept.append("OpDecorate %luma_out Location 0")
        is_annotation = lambda line: line.startswith("OpDecorate") or line.startswith("OpMemberDecorate")
        is_header = lambda line: line.startswith(("OpCapability", "OpExtension", "OpMemoryModel")) or " = OpExtInstImport " in line
        header, annotations = [line for line in kept if is_header(line)], [line for line in kept if is_annotation(line)]
        header += ['OpEntryPoint Fragment %luma_main "main" ' + " ".join(interface), "OpExecutionMode %luma_main OriginUpperLeft"]
        header = sorted(header, key=lambda line: not line.startswith("OpCapability"))
        rest = [line for line in kept if not is_header(line) and not is_annotation(line)]
        main = [f"%luma_main = OpFunction {void} None {existing or main_type}", "%luma_label = OpLabel", *main, f"%luma_result = OpFunctionCall {result} %{function} " + " ".join(arguments), "OpStore %luma_out %luma_result", "OpReturn", "OpFunctionEnd"]
        path = os.path.join(output, f"{shader}_{function}")
        built = tool("spirv-as", "--target-env", "vulkan1.2", "-o", path, input="\n".join(header + annotations + rest + declarations + body + main))
        assert built.returncode == 0, f"{shader} {function}: {built.stderr[:600]}"
        self.shader = optimize(path, path)

    def run(self, *arguments):
        """Each count x components, or count"""
        count = len(arguments[0])
        inputs = {i: [a[:, c] for c in range(a.shape[1])] if a.ndim == 2 else a for i, a in enumerate(np.asarray(argument, F32) for argument in arguments)}
        return self.shader.run(count, {}, {}, None, inputs)[0]


# ---- Inputs ----

IDS = [axis.ravel().astype(np.uint32) for axis in np.meshgrid(np.arange(WIDTH), np.arange(HEIGHT))] + [np.uint32(0)]


def image(texels):
    """count (x channels) to 4 channels, the missing ones 0 and alpha 1, as a texture has them"""
    texels = np.asarray(texels, F32).reshape(HEIGHT, WIDTH, -1)
    full = np.zeros((HEIGHT, WIDTH, 4), F32)
    full[..., 3] = 1
    full[..., :texels.shape[2]] = texels
    return Spirv.Texture(full)


def get_scene():
    """What the composite reads, by channel: {name: count x channels}"""
    random = np.random.default_rng(11)
    unorm = lambda *shape: random.integers(0, 256, shape).astype(F32) / F32(255)
    depth = (10 ** random.uniform(-6, -0.1, COUNT)).astype(F32)
    depth[::7] = 0
    depth[1::97], depth[2::97] = 1e-9, 1  # Beyond what 1 - depth can tell from the sky, and as near as it gets
    specular = unorm(COUNT, 4)
    specular[::5, :3] = random.integers(0, 14, (len(specular[::5]), 3)) / F32(255)  # Around the cut
    specular[3::11, 3] = [(127 if i % 2 else 128) / F32(255) for i in range(len(specular[3::11]))]
    specular[4::13, 3], specular[5::13, 3] = 1, 0
    normal = random.uniform(-1, 1, (COUNT, 2)).astype(np.float16).astype(F32)
    edges = F32([[0, 0], [1, 0], [0, -1], [1, 1], [-1, -1], [-0.0, 1], [0.5, 0.5], [-0.5, -0.5], [0, 0.5]])
    normal[:len(edges)] = edges
    depth[:len(edges)] = 0.1
    mask = np.stack([unorm(COUNT), random.integers(0, 4, COUNT) / F32(255)], -1)
    composite = (random.random((COUNT, 4)) * 4).astype(np.float16).astype(F32)
    kind = random.integers(0, 4, COUNT)
    distance = -(10 ** random.uniform(-3, 4.5, COUNT)).astype(np.float16).astype(F32)
    composite[:, 3] = np.choose(kind, [distance, np.full(COUNT, -NO_HIT, F32), np.zeros(COUNT, F32), np.abs(distance)])
    return {"viewdepthmap": depth, "viewspecularmap": specular, "viewnormalmap": normal, "reflectionsmaskmap": mask, "reflectionscompositemap": composite}


def run_surface(shader, normal, smoothness):
    """Normal and roughness, count x 4, and the smoothness"""
    written = shader.run(COUNT, {}, {0: image(normal), 1: image(smoothness)}, IDS)
    return written["image", UAV], written["image", UAV + 1][:, 0]


# ---- The surfaces against the game's functions ----

def load_game(spirv, output):
    game = {"normals": {name: GameFunction(spirv, name, function, output) for name, function in NORMALS.items()},
            "smoothnesses": {name: GameFunction(spirv, name, function, output) for name, function in SMOOTHNESSES.items()},
            "lighting": GameFunction(spirv, *LIGHTING, output), "composite": optimize(os.path.join(spirv, COMPOSITE + ".spv"), os.path.join(output, COMPOSITE))}
    return game


def get_smoothness(decoded):
    """As the composite and the rays use what the function returns: 0 where it wasn't above 0"""
    return decoded[:, 0] * (decoded[:, 1] > 0)


def check_surface(shader, game):
    scene = get_scene()
    normal, coded = scene["viewnormalmap"], scene["viewspecularmap"][:, 3]
    ours, ours_smoothness = run_surface(shader, normal, coded)
    for name, function in game["normals"].items():
        expected = function.run(normal)
        check(f"the normals are {name}'s, bit by bit", np.array_equal(ours[:, :3], expected) and np.abs(np.linalg.norm(expected, axis=1) - 1).max() < 1e-6)
    folded = np.abs(normal).sum(1) > 1
    check("both halves of the octahedron are in there", folded.sum() > 500 and (~folded).sum() > 500)
    for name, function in game["smoothnesses"].items():
        smoothness = get_smoothness(function.run(coded))
        roughness = (F32(1) - smoothness * F32(0.8)) ** 2
        error = np.abs(ours_smoothness - smoothness).max(), np.abs(ours[:, 3] - roughness).max()
        check(f"the smoothness is {name}'s, and the roughness from it", max(error) < 1.5e-7, f"off by {error[0]:.1e} {error[1]:.1e}")
    untraced = coded <= 0.5
    check("a surface without a sign above 0, never traced: smoothness 0, roughness 1", not ours_smoothness[untraced].any() and (ours[untraced, 3] == 1).all() and untraced.any())

    # The game's lighting with a lamp, against GGX with the roughness squared as alpha
    random = np.random.default_rng(5)
    unit = lambda: (lambda v: v / np.linalg.norm(v, axis=1, keepdims=True))(random.normal(size=(COUNT, 3)) + [0, 0, 2])
    n, v, l, color = unit(), unit(), unit(), random.random((COUNT, 3))
    theirs = game["lighting"].run(n, v, l, color, smoothness)
    alpha = ours[:, 3].astype(np.float64) ** 2
    h = (v + l) / np.linalg.norm(v + l, axis=1, keepdims=True)
    n_l, n_v, n_h, l_h = (np.clip((a * b).sum(1), 0, 1) for a, b in ((n, l), (n, v), (n, h), (l, h)))
    fresnel = color + (np.clip(color.sum(1) * 16.6665, 0, 1)[:, None] - color) * ((1 - l_h) ** 5)[:, None]
    distribution = alpha**2 / ((n_h**2 * (alpha**2 - 1) + 1) ** 2 + 1e-8)
    visibility = 1 / (4 * (n_l * (1 - alpha) + alpha) * (n_v * (1 - alpha) + alpha) + 1e-8)
    error = np.abs(fresnel * (distribution * visibility)[:, None] / np.maximum(theirs, 1e-6) - 1)[theirs > 1e-4].max()
    check("the game's lamps light a surface as GGX with the square of that roughness as alpha", error < 5e-3, f"off by {error:.1e}")

    # Any mix of numbers that aren't any
    random = np.random.default_rng(9)
    bad = F32([np.nan, np.inf, -np.inf, 65504, -65504, 1e30, -1e30, 0, -1, 2])
    broken = [np.where(random.random(texels.shape) < 0.5, random.choice(bad, texels.shape), texels) for texels in (normal, coded)]
    ours, ours_smoothness = run_surface(shader, *broken)
    bounded = np.stack([ours[:, 3], ours_smoothness])
    check("from NaN, infinite and far too large inputs: normals of length 1, smoothness and roughness from 0 to 1", np.abs(np.linalg.norm(ours[:, :3], axis=1) - 1).max() < 1e-5 and bounded.min() >= 0 and bounded.max() <= 1)


# ---- The game's composite ----

def run_composite(game, scene):
    """Without fog, probes, occlusion and dithers"""
    volume = Spirv.Texture3D(np.zeros((2, 2, 2, 4), F32))
    zeros = image(np.zeros((COUNT, 4)))
    view = game.pack((0, 0), {"projectionmatrixz": [0, 0, -1.00001, -0.06], "lightscatteringparms": [0, 200, 0, 0], "lightscatteringres": [160, 90, 64, 0], "boolean_bits": 1})
    instance = game.pack((1, 0), {"instancefragmentpositiontoviewtexture": [1, 1, 1 / WIDTH, 1 / HEIGHT], "texsize": [WIDTH, HEIGHT, 1 / WIDTH, 1 / HEIGHT], "boolean_bits": 0})
    textures = {place: image(scene[name]) for name, place in SOURCES.items()} | {3: Spirv.PointSampler(), 6: image(np.full((COUNT, 3), 0.8)), 17: volume, 18: Spirv.Texture3D(np.ones((2, 2, 2, 4), F32)), 19: volume}
    textures |= {(1, 1): zeros, (1, 2): zeros, (1, 3): zeros}
    buffers = {0: view, 1: bytes(4096), 11: bytes(4096), 12: bytes(65536), 13: bytes(65536), (1, 0): instance}
    return game.run(COUNT, buffers, textures, IDS)["image", (1, 1)][:, :3]


def check_composite(composite):
    scene = get_scene()
    ground = F32(1) - scene["viewdepthmap"] < 1
    is_opaque = np.round(scene["reflectionsmaskmap"][:, 1] * 255) == 1
    before = run_composite(composite, scene)
    check("the composite has no use for the reflections of anything but the opaque surfaces", not before[ground & ~is_opaque].any() and before[ground & is_opaque].any())
    colors = scene["reflectionscompositemap"].copy()
    colors[:, 3] = 0
    check("the composite's result is the same with the distances in alpha and without", np.array_equal(before, run_composite(composite, scene | {"reflectionscompositemap": colors})))


# ---- The game's shaders and the alpha of the reflections ----

SAMPLES = {*range(87, 99)}


class AlphaReads:
    """What a shader does with the 4th channel of what it reads from the image `name`: its instructions that use it, or that can't be followed"""

    def __init__(self, data, name):
        words = struct.unpack(f"<{len(data) // 4}I", data)
        instructions, position = [], 5
        while position < len(words):
            size, op = words[position] >> 16, words[position] & 0xFFFF
            instructions.append((op, words[position + 1:position + size]))
            position += size
        text = lambda w: struct.pack(f"<{len(w)}I", *w).split(b"\0")[0].decode()
        named = {w[0] for op, w in instructions if op == 5 and text(w[1:]) == name}
        images = {w[1] for op, w in instructions if op == 59 and w[1] in named}
        constants = {w[1]: w[2] for op, w in instructions if op == 43}
        self.is_declared, self.reads, self.uses = bool(images), 0, set()
        code = instructions[next((i for i, (op, _) in enumerate(instructions) if op == 54), len(instructions)):]
        handles, colors, variables, pointers = set(), set(), set(), {}
        for _ in range(3):  # A variable may be read further up in a loop
            self.reads = 0
            for op, w in code:
                if op == 8 or not any(word in images or word in handles or word in colors or word in variables or word in pointers for word in w):
                    continue
                if op == 61 and w[2] in images or op in (86, 100) and w[2] in handles:
                    handles.add(w[1])
                elif op in SAMPLES and w[2] in handles:
                    self.reads += 1
                    if op not in (96, 97):
                        colors.add(w[1])
                    elif op == 97 or constants.get(w[4]) == 3:
                        self.uses.add((op, w))
                elif op == 99 and w[0] in handles and not any(word in colors for word in w[1:]) or op in (103, 104, 106) and w[2] in handles:
                    pass  # A write, or its size
                elif op == 62 and w[1] in colors and w[0] not in pointers and w[0] not in images:
                    variables.add(w[0])
                elif op == 62 and w[0] in variables or op == 62 and w[0] in pointers:
                    pass  # Something else over it
                elif op == 61 and w[2] in variables:
                    colors.add(w[1])
                elif op == 65 and w[2] in variables and len(w) == 4 and constants.get(w[3]) in (0, 1, 2):
                    pointers[w[1]] = constants[w[3]]
                elif op == 61 and w[2] in pointers:
                    pass
                elif op == 81 and w[2] in colors and w[3] in (0, 1, 2):
                    pass
                elif op == 79 and all((literal < 4 and (w[2] not in colors or literal < 3)) or (literal >= 4 and (w[3] not in colors or literal - 4 < 3)) for literal in w[4:]):
                    pass
                else:
                    self.uses.add((op, w))


def check_alpha_reads(spirv):
    found = {name: [0, 0, []] for name in ("reflectionscompositemap", "imagebufferreflectionscomposite")}
    files = glob.glob(os.path.join(glob.escape(spirv), "*.spv"))
    for path in files:
        with open(path, "rb") as file:
            data = file.read()
        for name, entry in found.items():
            if name.encode() + b"\0" in data:
                reads = AlphaReads(data, name)
                entry[0] += reads.is_declared
                entry[1] += reads.reads > 0
                entry[2] += [f"{os.path.basename(path)} {sorted(reads.uses)[:3]}"] if reads.uses else []
    for name, (declared, reading, using) in found.items():
        check(f"no shader of the game uses the alpha of {name}", not using and declared > 50, f"{len(files)} shaders, {declared} have it, {reading} read it, {len(using)} use its alpha {using[:4]}")
    with open(os.path.join(spirv, COMPOSITE + ".spv"), "rb") as file:
        data = file.read()
    check("the same search finds the composite's use of the smoothness, in another image's alpha", AlphaReads(data, "viewspecularmap").uses and not AlphaReads(data, "viewnormalmap").uses)


# ---- RayPlan.hpp and Main.cpp ----

def check_code(output, replaced=None):
    """The header, or with the replacement in it"""
    os.makedirs(output, exist_ok=True)
    source = shutil.copy(os.path.join(HERE, "RayPlanCheck.cpp"), output)
    with open(HEADER, encoding="utf-8") as header:
        code = header.read()
    if replaced:
        code = replace_all(code, replaced, "RayPlan.hpp")
    with open(os.path.join(output, "RayPlan.hpp"), "w", encoding="utf-8") as header:  # Next to the source, so before the game's
        header.write(code)
    failed, printed = Native.run(output, [source], game="DOOM Eternal")
    if failed is None:
        check("RayPlanCheck.cpp builds without warnings", False, printed)
        return
    lines = [line for line in printed.splitlines() if line[:4] in ("ok  ", "FAIL")]
    for line in lines:
        check("C++: " + line[5:], line.startswith("ok"))
    check("C++: all of its checks ran", failed == sum(line.startswith("FAIL") for line in lines) and len(lines) == 8, f"exit code {failed}, {len(lines)} checks")


def find_registered(code, headers, call):
    """The names that each `call` in Main.cpp registers: its own one, or those that the loop around it goes over, which can be a list of a header's"""
    found = set()
    for place in re.finditer(re.escape(call) + r"\((?:\{\.name = )?(\"?)(\w+)", code):
        is_text, name = place.groups()
        if is_text:
            found.add(name)
            continue
        loop = code[code.rindex("for (", 0, place.start()):place.start()]
        names = loop[loop.index(f"{name}"):]
        for constant in re.findall(r" : DoomEternal::(\w+)\)", loop):
            names += re.search(rf"\b{constant} = (.*?);", headers, re.DOTALL).group(1)
        found |= set(re.findall(r'"(doom_eternal_\w+|DoomEternal_\w+)"', names))
    return found


def check_registration(replaced=None):
    """Core makes no texture and finds no shader that isn't registered, and Luma's passes quietly do nothing without theirs"""
    with open(MAIN, encoding="utf-8") as source:
        code = source.read()
    if replaced:
        code = replace_all(code, replaced, "Main.cpp")
    headers = ""
    for path in sorted(glob.glob(os.path.join(glob.escape(os.path.dirname(MAIN)), "*.hpp"))):
        with open(path, encoding="utf-8") as header:
            headers += header.read()
    for kind, prefix, call, least in (("texture", "doom_eternal_", "DB::RegisterRuntimeTexture", 26), ("shader", "DoomEternal_", "Shaders::Files::AddCustom", 13)):
        used = set(re.findall(rf'"({prefix}\w+)"_h', code + headers)) | set(re.findall(rf'(?:Hash::Name|\bget)\("({prefix}\w+)"', code + headers))
        registered = {name for name in find_registered(code, headers, call) if name.startswith(prefix)}
        check(f"Main.cpp registers each {kind} that it uses", len(used) > least and used == registered, f"{len(used)}, different: {sorted(used ^ registered)}")


SHADER_MUTATIONS = {
    "the smoothness without its sign": ("signedSmoothness > 0.0 ? min(sqr(signedSmoothness), 1.0) : 0.0", "min(sqr(signedSmoothness), 1.0)"),
    "the smoothness as it's stored": ("min(sqr(signedSmoothness), 1.0)", "min(signedSmoothness, 1.0)"),
    "an endless smoothness": ("min(sqr(signedSmoothness), 1.0)", "sqr(signedSmoothness)"),
    "GGX's alpha as the roughness": ("return sqr(1.0 - smoothness * 0.8)", "return sqr(sqr(1.0 - smoothness * 0.8))"),
    "a roughness that isn't squared": ("return sqr(1.0 - smoothness * 0.8)", "return 1.0 - smoothness * 0.8"),
    "a roughness down to 0": ("smoothness * 0.8", "smoothness"),
    "normals from 0 to 1": ("float3 normal = float3(encoded", "encoded = encoded * 2.0 - 1.0;\n   float3 normal = float3(encoded"),
    "normals without the lower half": ("normal.z < 0.0", "normal.z < -10.0"),
    "the lower half's axes swapped": ("abs(encoded.yx)", "abs(encoded.xy)"),
    "normals that aren't normalized": ("return normalize(normal)", "return normal"),
    "NaN in the normals": ("all(abs(encoded) < 65504.0) ? encoded : 0.0", "encoded"),
}
CODE_MUTATIONS = {
    "the setting without ray tracing": ("request.is_traced && request.full_size", "request.full_size"),
    "full size without the setting": ("request.is_traced && request.full_size", "request.is_traced"),
    "a lower limit and a blur with the game's rays": ("full_size && request.can_patch && request.rough", "request.can_patch && request.rough"),
    "a limit above the player's": ("players < 0.4f ? (", "players < 0.f ? ("),
    "a limit below 0": ("(players > 0.f ? players : 0.f)", "players"),
    "mirrors on rough surfaces": ("full_size && request.can_patch && request.rough", "full_size && request.rough"),
    "rough surfaces without the setting": ("full_size && request.can_patch && request.rough", "full_size && request.can_patch"),
}
MAIN_MUTATIONS = {
    "a texture that isn't registered": ('"doom_eternal_canvas", "doom_eternal_motion_vectors"', '"doom_eternal_motion_vectors"'),
    "a texture of its own that isn't registered": ('   DB::RegisterRuntimeTexture("doom_eternal_ao_geo_ids", DB::Invalidation::SwapchainResize | DB::Invalidation::Idle);\n', ""),
    "a header's textures that aren't registered": ("for (const std::string_view name : DoomEternal::AO_TEXTURES)\n", 'for (const std::string_view name : {"doom_eternal_ao"})\n'),
    "a header's shaders that aren't registered": ("for (const auto& [name, entry] : DoomEternal::AO_SHADERS)\n", 'for (const auto& [name, entry] : {std::pair{"DoomEternal_AOInputs", "inputs_cs"}})\n'),
    "a shader that isn't registered": ('{"DoomEternal_SRMask", "mask_cs"}, ', ""),
}


def replace_all(code, replaced, text):
    for old, new in zip(replaced[::2], replaced[1::2]):
        assert code.count(old) == 1, f"{text}: {old}"
        code = code.replace(old, new)
    return code


def take():
    taken = results[:]
    results.clear()
    return taken


def run_shader_mutation(text, replaced, game):
    with tempfile.TemporaryDirectory() as output:
        os.makedirs(os.path.join(output, "Includes"))
        with open(os.path.join(GAME, INCLUDE), encoding="utf-8") as source, open(os.path.join(output, INCLUDE), "w", encoding="utf-8") as target:
            target.write(replace_all(source.read(), replaced, text))
        check_surface(compile_surface(output), game)
    return take()


def run_code_mutation(text, replaced):
    with tempfile.TemporaryDirectory() as output:
        check_code(output, replaced)
    return take()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("spirv")
    parser.add_argument("--mutations", action="store_true")
    parser.add_argument("--quiet", action="store_true", help="only what fails")
    arguments = parser.parse_args()
    failures = []
    with tempfile.TemporaryDirectory() as output:
        game = load_game(arguments.spirv, output)
        check_surface(compile_surface(output), game)
        check_composite(game["composite"])
        check_alpha_reads(arguments.spirv)
        check_code(os.path.join(output, "code"))
        check_registration()
        taken = take()
        for passed, name, detail in taken:
            if not passed or not arguments.quiet:
                print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
            failures += [] if passed else [name]
        print(f"{len(taken)} checks, {len(failures)} failures")
        if arguments.mutations and not failures:
            with concurrent.futures.ProcessPoolExecutor(6) as pool:
                jobs = {text: pool.submit(run_shader_mutation, text, replaced, game) for text, replaced in SHADER_MUTATIONS.items()}
                jobs |= {text: pool.submit(run_code_mutation, text, replaced) for text, replaced in CODE_MUTATIONS.items()}
                for text, job in jobs.items():
                    caught = [name for passed, name, _ in job.result() if not passed]
                    built = not any("builds without" in name or "compiles without" in name for name in caught)
                    print(f"{'ok  ' if caught and built else 'FAIL'} mutation, {text}: {len(caught)} checks fail{', first: ' + caught[0] if caught else ''}")
                    failures += [] if caught and built else [text]
            for text, replaced in MAIN_MUTATIONS.items():
                check_registration(replaced)
                caught = [name for passed, name, _ in take() if not passed]
                print(f"{'ok  ' if caught else 'FAIL'} mutation, {text}: {len(caught)} checks fail")
                failures += [] if caught else [text]
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
