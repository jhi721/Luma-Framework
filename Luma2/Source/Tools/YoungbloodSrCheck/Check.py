"""Wolfenstein: Youngblood: the C++ side of its Render Scale and of frame generation's camera, on the CPU. No game and no GPU.

    python Check.py [--game <Youngblood_x64vk.exe>] [--shaders <folder of its SPIR-V, "<hash>.<stage>.spv">]

ScaleCheck.cpp: the sizes, the jitter's phases, the engine's variables and what runs in the place of its calls. --game also looks for the engine's
code in the executable. CameraCheck.cpp: the camera's matrices against the shader's motion vectors. ShaderCheck.cpp, with --shaders:
the game's pixel shaders that Render Scale and Ray Reconstruction change, through the Vulkan SDK's validator. GuideCheck.py, with --shaders: Ray
Reconstruction's shaders. Needs Visual Studio."""
import argparse
import concurrent.futures
import os
import re
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Native  # noqa: E402



def drop_known_fault(file):
    """The validator stops at the game's own FindUMsb of 64 bit numbers: an undefined value in its place"""
    with open(file, "rb") as module:
        code = module.read()
    words = list(struct.unpack(f"<{len(code) // 4}I", code))
    at = 5
    while at < len(words):
        length = words[at] >> 16
        if words[at] & 0xFFFF == 12 and words[at + 4] == 75:
            words[at], words[at + 3:at + length] = 3 << 16 | 1, [1 << 16] * (length - 3)
        at += length
    with open(file, "wb") as module:
        module.write(struct.pack(f"<{len(words)}I", *words))

def check_rays(shaders, patched):
    """The ray generation shaders decompiled before and after RayJitterPatch.hpp: what isn't as it should be"""
    def decompile(file):
        tool = os.path.join(os.environ["VULKAN_SDK"], "Bin", "spirv-cross.exe")
        text = subprocess.run([tool, "-V", "--version", "460", "--no-es", file], capture_output=True, text=True, check=True).stdout
        return [line.strip() for line in text.splitlines() if line.strip()]

    def halton(index, base):
        value, digit = 0.0, 1.0
        while index:
            digit /= base
            value += digit * (index % base)
            index //= base
        return value

    # What a pixel shows was at its middle minus the image's jitter: (-x, y) of the sequence in pixels, y down
    expected = [(halton(i + 1, 3) - 0.5, 0.5 - halton(i + 1, 2)) for i in range(32)]
    near = lambda a, b: all(abs(x - y) < 1e-6 for x, y in zip(a, b, strict=True))
    f32 = lambda value: struct.unpack("<f", struct.pack("<f", value))[0]
    number = r"(-?[\d.e-]+)"
    test = rf"float (\w+) = fract\(\w+\._m19\.y\);\nbool %s = \(abs\(\1 - {number}\) < {number}\) \|\| \(abs\(\1 - {number}\) < {number}\);"
    wrong = []
    for name in ("A36503BF", "AFCFDDD3"):
        before = decompile(os.path.join(shaders, name + ".5313.spv"))
        for kind in ("jitter", "offset", "rays", "reverse"):  # The last two are both, in either order
            after = decompile(os.path.join(patched, f"{name}.{kind}.spv"))
            added, removed = [line for line in after if line not in before], [line for line in before if line not in after]
            text, title = "\n".join(added), f"{name}.{kind}"
            has_jitter, has_offset = kind != "offset", kind != "jitter"
            if (len(added), len(removed)) != (8 * has_jitter + 3 * has_offset, 2 * has_jitter + has_offset):
                wrong.append(f"{title}: {len(added)} lines for {len(removed)} of the game's")
                continue

            def get_test(change):  # Of the blur's radius
                found = re.search(test % change, text)
                values = [float(value) for value in found.groups()[1:]] if found else [0] * 4
                return lambda radius: any(abs(f32(radius) % 1 - values[i]) < values[i + 1] for i in (0, 2))

            jitter = re.search(r"int (\w+) = int\(\w+\._m6\.x\);\nfloat (\w+) = \(\(\1 & 1\) == 0\) \? 0\.25 : \(-0\.25\);\nfloat (\w+) = \2 \* .*;\n(?:.*\n)*?"
                               r"int (\w+) = \1 & 31;\nvec2 \w+ = \(vec2\(gl_LaunchIDNV\.xy\) \+ vec2\(0\.5\)\) \+ vec2\((\w+) \? (\w+)\[\4\]\.x : \3, \5 \? \6\[\4\]\.y : \3\);", text)
            offset = re.search(rf"\(\((\w+) \? {number} : {number}\) \+ \(\(\1 \? {number} : {number}\) \* ", text)
            if bool(jitter) != has_jitter or bool(offset) != has_offset:
                wrong.append(f"{title}: another change than the patch's")
                continue
            if jitter:
                table = next(line for line in added if f" {jitter[6]}[32] = " in line)
                if any(not near(map(float, got), wanted) for got, wanted in zip(re.findall(rf"vec2\({number}, {number}\)", table), expected, strict=True)):
                    wrong.append(f"{title}: the table isn't the jitter's")
            if offset:
                line = next(line for line in added if offset[0] in line)
                if line.replace(offset[0], f"({offset[3]} + ({offset[5]} * ") not in removed:
                    wrong.append(f"{title}: more than the offset's numbers changed")
            for player in (0, 2, 50, 300):
                for change in range(4):
                    radius = player + change / 128
                    if jitter and get_test(jitter[5])(radius) != bool(change & 1):
                        wrong.append(f"{title}: the jitter at a radius of {radius}")
                    if offset:
                        is_on = get_test(offset[1])(radius)
                        got = [float(offset[2 if is_on else 3]), float(offset[4 if is_on else 5])]
                        if not near(got, (0.001, 0.0015) if change & 2 else (0.005, 0.007)):
                            wrong.append(f"{title}: the offset at a radius of {radius}: {got}")
    return wrong


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--game")
    parser.add_argument("--shaders")
    arguments = parser.parse_args()
    core = os.path.join(Native.LUMA2, "Source", "Core")
    checks = [  # Built and run next to each other
        ([os.path.join(HERE, "ScaleCheck.cpp"), os.path.join(core, "System", "MemoryScan.cpp")], [os.path.abspath(arguments.game)] if arguments.game else []),
        ([os.path.join(HERE, "CameraCheck.cpp"), os.path.join(core, "Effects", "MotionVectors", "MotionVectorObjects.cpp")], []),
    ]
    total = 0
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as output:
        shader_check = arguments.shaders and os.path.exists(os.path.join(HERE, "ShaderCheck.cpp"))
        patched = os.path.join(output, "patched")
        os.makedirs(patched)
        if shader_check:
            checks.append(([os.path.join(HERE, "ShaderCheck.cpp"), os.path.join(core, "Shaders", "ShaderOutputClampSpirv.cpp")], [os.path.abspath(arguments.shaders), patched]))
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            guides = pool.submit(subprocess.run, [sys.executable, os.path.join(HERE, "GuideCheck.py"), os.path.abspath(arguments.shaders)], capture_output=True, text=True) if shader_check else None
            runs = list(pool.map(lambda entry: Native.run(output, entry[0], *entry[1], game="Wolfenstein Youngblood"), checks))
        for (sources, _), (failed, printed) in zip(checks, runs):
            print(printed, end="")
            if failed is None:
                print(f"FAIL {os.path.basename(sources[0])} doesn't build")
            total += 1 if failed is None else failed
        if shader_check:
            validator = os.path.join(os.environ["VULKAN_SDK"], "Bin", "spirv-val.exe")
            files = [os.path.join(patched, name) for name in os.listdir(patched)]
            for file in files:
                drop_known_fault(file)
            with concurrent.futures.ThreadPoolExecutor(4) as pool:
                results = list(pool.map(lambda file: subprocess.run([validator, "--target-env", "vulkan1.1", file], capture_output=True, text=True), files))
            broken = [f"{os.path.basename(file)}: {result.stderr.strip()[:200]}" for file, result in zip(files, results) if result.returncode]
            print(f"{'FAIL' if broken or not files else 'ok  '} the {len(files)} changed shaders are valid", *broken[:3], sep="\n     " if broken else "")
            total += bool(broken) or not files
            rays = check_rays(arguments.shaders, patched)
            print(f"{'FAIL' if rays else 'ok  '} the rays: the game's own without a mark, else against the jitter of the frame's phase, from nearer to the surface, or both", *rays, sep="\n     " if rays else "")
            total += bool(rays)
            guides = guides.result()
            print(guides.stdout + guides.stderr, end="")
            total += guides.returncode
    print(f"{total} failed")
    sys.exit(total != 0)
