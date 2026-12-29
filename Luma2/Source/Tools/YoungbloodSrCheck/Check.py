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

    wrong = []
    for name in ("A36503BF", "AFCFDDD3"):
        before, after = decompile(os.path.join(shaders, name + ".5313.spv")), decompile(os.path.join(patched, name + ".rays.spv"))
        added, removed = [line for line in after if line not in before], [line for line in before if line not in after]
        text = "\n".join(added)
        table = [(float(x), float(y)) for x, y in re.findall(r"vec2\((-?[\d.e-]+), (-?[\d.e-]+)\)", next((line for line in added if "[32] = " in line), ""))]
        # The image moves by (-x, y) of the sequence in pixels, y down: what a pixel shows was at its middle minus that
        expected = [(halton(i + 1, 3) - 0.5, 0.5 - halton(i + 1, 2)) for i in range(32)]
        if len(table) != 32 or any(abs(a - b) > 1e-6 for got, wanted in zip(table, expected) for a, b in zip(got, wanted)):
            wrong.append(f"{name}: the table isn't the jitter's")
        shape = re.search(r"int (\w+) = int\((\w+)\._m6\.x\);\n.*?\(\(\1 & 1\) == 0\) \? 0\.25 : \(-0\.25\);\nfloat (\w+) = .*\nbool (\w+) = abs\(fract\(\2\._m19\.y\) - 0\.7578125\) < 0\.0009765625;\n"
                          r"int (\w+) = \1 & 31;\nvec2 \w+ = \(vec2\(gl_LaunchIDNV\.xy\) \+ vec2\(0\.5\)\) \+ vec2\(\4 \? (\w+)\[\5\]\.x : \3, \4 \? \6\[\5\]\.y : \3\);", text)
        if not shape or len(added) != 7 or len(removed) != 2:
            wrong.append(f"{name}: {len(added)} lines for {len(removed)} of the game's")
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
            print(f"{'FAIL' if rays else 'ok  '} the rays: the game's own without the mark, else against the jitter of the frame's phase", *rays, sep="\n     " if rays else "")
            total += bool(rays)
            guides = guides.result()
            print(guides.stdout + guides.stderr, end="")
            total += guides.returncode
    print(f"{total} failed")
    sys.exit(total != 0)
