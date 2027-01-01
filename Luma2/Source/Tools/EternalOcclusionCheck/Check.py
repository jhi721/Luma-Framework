"""DOOM Eternal: the reflections without the directional occlusion, on the GPU. No game.

    python Check.py <folder with the game's SPIR-V with names ("spv_named"), <hash>.<stage>.spv> [--quiet] [--mutations] [--time]

Compiles Luma_DoomEternal_ReflectionsOcclusion.hlsl as Core does for Vulkan, with warnings as failures, and runs it in front of the game's own composites
(OcclusionCheck.cpp, which has ReflectionsOcclusion.hpp too): the rays have to come out whole, and the probes as dim as before, with an occlusion of 8 bits, the game's, and of 16. --mutations: faults put into
the shader and the header on purpose, each of which has to fail. --time: GPU time at 3840x2160.
Runs on an NVIDIA GPU and on an AMD one, where they are there. Only the AMD one can run AMD's composite, and only its
driver's filter gives values between two steps of 16 bits.
VULKAN_SDK: for dxc and spirv-val. Needs Visual Studio."""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Native  # noqa: E402

LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME = os.path.join(LUMA2, "Resources", "DOOM Eternal", "Shaders")
CORE = os.path.join(LUMA2, "Resources", "Global", "Shaders")
FILE = "Luma_DoomEternal_ReflectionsOcclusion.hlsl"
HEADER = os.path.join(LUMA2, "Source", "Games", "DOOM Eternal", "ReflectionsOcclusion.hpp")
ENTRY = "occlusion_cs"
COMPOSITES = "E0BE29F7.cs.spv", "E222EDBB.cs.spv"  # NVIDIA's and Intel's, AMD's
# What ReflectionsOcclusion.hpp and the shader need of both: image or buffer to {set, binding}, constant to its offset
PLACES = {"directionalocclusionmap": (0, 6), "viewnormalmap": (0, 8), "reflectionsmaskmap": (0, 9), "reflectionscompositemap": (0, 10), "viewUniforms": (0, 0), "instanceUniforms": (1, 0)}
OFFSETS = {"ssdoparms": 64, "instancefragmentpositiontoviewtexture": 0}
# Core's by shader model (Compiler::AddSpirvArgs), and both values of what a build defines
TARGETS = [("cs_6_0", "vulkan1.0", 0), ("cs_6_0", "vulkan1.0", 1), ("cs_6_5", "vulkan1.1spirv1.4", 0)]
CHECKS = {"NVIDIA": 6 + 45, "AMD": 6 + 2 * 45}  # OcclusionCheck.cpp's, by GPU


def tool(name, *arguments):
    return subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", name + ".exe"), *arguments], capture_output=True, text=True)


def compile_ours(source, output, target=TARGETS[0]):
    """Returns the path of the SPIR-V, or None and why"""
    model, environment, development = target
    command = ["-T", model, "-E", ENTRY, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=" + environment, "-WX", "-I", GAME, "-I", CORE]
    command += ["-fvk-b-shift", "48", "0", "-fvk-s-shift", "64", "all", "-fvk-u-shift", "96", "all", "-fspv-use-unknown-image-format"]
    for define in ["_VULKAN=1", "_D3D11=0", "_D3D12=0", f"DEVELOPMENT={development}", "TEST=0"] + [f"LUMA_{name}_CB_INDEX=b{slot}, space7" for name, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]:
        command += ["-D", define]
    path = os.path.join(output, f"{model}_{development}.spv")
    built = tool("dxc", *command, source, "-Fo", path)
    if built.returncode:
        return None, (built.stdout + built.stderr)[:800]
    validation = tool("spirv-val", "--target-env", environment.replace("vulkan1.1spirv1.4", "vulkan1.1spv1.4"), path)
    return (None, validation.stderr[:800]) if validation.returncode else (path, "")


def read_layout(path):
    """Names to {set, binding}, and members to offsets"""
    with open(path, "rb") as file:
        data = file.read()
    words, position = struct.unpack(f"<{len(data) // 4}I", data), 5
    names, members, places, offsets = {}, {}, {}, {}
    text = lambda w: struct.pack(f"<{len(w)}I", *w).split(b"\0")[0].decode()
    while position < len(words):
        size, op = words[position] >> 16, words[position] & 0xFFFF
        w = words[position + 1:position + size]
        position += size
        if op == 5:
            names[w[0]] = text(w[1:])
        elif op == 6:
            members[w[0], w[1]] = text(w[2:])
        elif op == 71 and w[1] in (33, 34):
            places.setdefault(w[0], {})[w[1]] = w[2]
        elif op == 72 and w[2] == 35:
            offsets[w[0], w[1]] = w[3]
    return {names.get(variable): (place.get(34, 0), place.get(33)) for variable, place in places.items()}, {members.get(member): offset for member, offset in offsets.items()}


def read(path):
    with open(path, encoding="utf-8") as file:
        return file.read()


def read_shader():
    """With the includes that have its math in them, so that the mutations find all of it"""
    code = read(os.path.join(GAME, FILE))
    for include in ("ReflectionSurface.hlsl", "ReflectionsOcclusion.hlsl"):
        code = replace_all(code, (f'#include "Includes/{include}"\n', read(os.path.join(GAME, "Includes", include))), FILE)
    return code


def write(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as file:
        file.write(text)


def replace_all(code, replaced, text):
    for old, new in zip(replaced[::2], replaced[1::2]):
        assert code.count(old) == 1, f"{text}: {old}"
        code = code.replace(old, new)
    return code


def build(output, shader, replaced=None):
    """With the header or one with the replacement in it. Returns the executable, or None and the compiler's lines."""
    os.makedirs(output, exist_ok=True)
    source = shutil.copy(os.path.join(HERE, "OcclusionCheck.cpp"), output)
    code = read(HEADER)
    write(os.path.join(output, "ReflectionsOcclusion.hpp"), replace_all(code, replaced, "ReflectionsOcclusion.hpp") if replaced else code)  # Next to the source, so before the game's
    failed, printed = Native.run(output, [source], shader, game="DOOM Eternal")
    return None if failed is None else os.path.join(output, "OcclusionCheck.exe"), printed.splitlines()


def run(executable, shader, arguments):
    return subprocess.run([executable, shader, *arguments], capture_output=True, text=True).stdout.splitlines()


SHADER_MUTATIONS = {
    "the reflections as they are": ("reflections /= factor;", ""),
    "multiplied": ("reflections /= factor;", "reflections *= factor;"),
    "without the square of the square": ("return sqr(sqr(light));", "return sqr(light);"),
    "another power": ("normal)), 0.7)", "normal)), 0.72)"),
    "the occlusion without its rounding": ("round(saturate(encoded) * 65535.0) / 65535.0", "encoded"),
    "the occlusion rounded to 8 bits": ("round(saturate(encoded) * 65535.0) / 65535.0", "round(encoded * 255.0) / 255.0"),
    "the occlusion by the nearest pixel": ("OcclusionMap.SampleLevel(LinearSampler", "OcclusionMap.SampleLevel(PointSampler"),
    "every surface's reflections": ("uint(mask.y * 255.0 + 0.5) == 1", "true"),
    "the blended surfaces'": ("+ 0.5) == 1", "+ 0.5) == 2"),
    "a quotient of any size": ("if (max3(reflections) < factor * MaxHalf)", "if (true)"),
    "an early end of the division": ("factor * MaxHalf", "factor * 64.0"),
    "one channel's size": ("max3(reflections)", "reflections.r"),
    "probes without occlusion where it doesn't fit": ("weight = 1.0;", ""),
    "the occlusion left there": ("occlusion = normal < 0.0 ? 1.0 : 0.0;", ""),
    "a direction in front of the surface": ("normal < 0.0 ? 1.0 : 0.0", "normal < 0.0 ? 0.0 : 1.0"),
    "the lower half of the normals": ("normal.z < 0.0", "normal.z < -10.0"),
    "normals that aren't normalized": ("return normalize(normal)", "return normal"),
    "the lower half's axes swapped": ("abs(encoded.yx)", "abs(encoded.xy)"),
    "the rays' distances lost": ("ReflectionsOutput[id.xy] = reflections;", "ReflectionsOutput[id.xy] = float4(reflections.rgb, 1.0);"),
    "a corner of each pixel": ("(id.xy + 0.5)", "id.xy"),
    "two inputs swapped": ("NormalMap : register(t1)", "NormalMap : register(t2)", "MaskMap : register(t2)", "MaskMap : register(t1)"),
    "two outputs swapped": ("ReflectionsOutput : register(u0)", "ReflectionsOutput : register(u2)", "OcclusionOutput : register(u2)", "OcclusionOutput : register(u0)"),
}
HEADER_MUTATIONS = {
    "always an occlusion": ("occlusion_parms.x > 0.f", "occlusion_parms.x >= 0.f"),
    "normals of any size, a part of the images": ("sizes[size_t(OcclusionSource::Normals)] != size", "false", "< 1.f / 512.f", "< 4.f"),
    "outputs in each other's place": ("{.replaced = OcclusionSource::Reflections,", "{.replaced = OcclusionSource::Occlusion,", "{.replaced = OcclusionSource::Occlusion, .format = VK_FORMAT_R16G16B16A16_UNORM}", "{.replaced = OcclusionSource::Reflections, .format = VK_FORMAT_R16G16B16A16_UNORM}"),
    "an occlusion of halves": (".format = VK_FORMAT_R16G16B16A16_UNORM", ".format = VK_FORMAT_R16G16B16A16_SFLOAT"),
    "an occlusion of 8 bits": (".format = VK_FORMAT_R16G16B16A16_UNORM", ".format = VK_FORMAT_R8G8B8A8_UNORM"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("spirv")
    parser.add_argument("--mutations", action="store_true")
    parser.add_argument("--time", action="store_true")
    parser.add_argument("--quiet", action="store_true", help="only what fails")
    options = parser.parse_args()
    lines, failures = [], 0
    check = lambda name, passed, detail="": lines.append(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
    composites = [os.path.join(options.spirv, name) for name in COMPOSITES]
    find_failures = lambda executable, shader: next((failed for gpu in CHECKS if (failed := [line for line in run(executable, shader, [*composites, gpu]) if line.startswith("FAIL")])), [])  # On AMD if none on NVIDIA
    with tempfile.TemporaryDirectory() as output:
        shaders = [compile_ours(os.path.join(GAME, FILE), output, target) for target in TARGETS]
        for target, (path, problem) in zip(TARGETS, shaders):
            check(f"{ENTRY}, {target[0]} for {target[1]}, DEVELOPMENT {target[2]}: compiles without warnings, valid SPIR-V", path, problem)
        if all(path for path, _ in shaders):
            places, offsets = read_layout(shaders[0][0])
            check("the shader's bindings: 4 images, a constant buffer, 2 samplers, 3 storage images", sorted(place for place in places.values()) == [(0, i) for i in (0, 1, 2, 3, 48, 64, 65, 96, 97, 98)], f"{places}")
            for name, path in zip(COMPOSITES, composites):
                places, offsets = read_layout(path)
                check(f"{name}: images, constant buffers and offsets are where the header has them", all(places.get(key) == value for key, value in PLACES.items()) and all(offsets.get(key) == value for key, value in OFFSETS.items()))
            executable, printed = build(os.path.join(output, "code"), shaders[0][0])
            check("OcclusionCheck.cpp builds without warnings", executable, "" if executable else "\n".join(printed))
            for gpu, count in CHECKS.items() if executable else ():
                printed = run(executable, shaders[0][0], [*composites, gpu] + (["--time"] if options.time else []))
                lines += [line if line.startswith("time") else f"{line[:5]}{gpu}: {line[5:]}" for line in printed]
                ran = sum(line[:4] in ("ok  ", "FAIL") for line in printed)
                check(f"{gpu}: all checks ran", ran == count or any(line.startswith("skip") for line in printed), f"{ran}")
        failures = sum(line.startswith("FAIL") for line in lines)
        print("\n".join(line for line in lines if not options.quiet or not line.startswith("ok  ")))
        print(f"{sum(line[:4] in ('ok  ', 'FAIL') for line in lines)} checks, {failures} failures")
        if options.mutations and not failures:
            mutation = os.path.join(output, "mutation")  # The real shader stays for the header's
            os.makedirs(mutation)
            for text, replaced in SHADER_MUTATIONS.items():
                source = os.path.join(mutation, FILE)
                write(source, replace_all(read_shader(), replaced, text))
                path, problem = compile_ours(source, mutation)
                caught = find_failures(executable, path) if path else []
                failures += not caught
                print(f"{'ok  ' if caught else 'FAIL'} mutation, {text}: {len(caught)} checks fail{', first: ' + caught[0][5:] if caught else ' ' + problem}")
            for text, replaced in HEADER_MUTATIONS.items():
                built, printed = build(mutation, shaders[0][0], replaced)
                caught = find_failures(built, shaders[0][0]) if built else []
                failures += not caught
                print(f"{'ok  ' if caught else 'FAIL'} mutation, {text}: {len(caught)} checks fail{', first: ' + caught[0][5:] if caught else ''}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
