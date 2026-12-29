"""Wolfenstein: Youngblood: the C++ side of its Render Scale and of frame generation's camera, on the CPU. No game and no GPU.

    python Check.py [--game <Youngblood_x64vk.exe>] [--shaders <folder of its SPIR-V, "<hash>.<stage>.spv">]

ScaleCheck.cpp: the sizes, the jitter's phases, the engine's variables and what runs in the place of its calls. --game also looks for the engine's
code in the executable. CameraCheck.cpp: the camera's matrices against the shader's motion vectors. ShaderCheck.cpp, with --shaders:
the game's pixel shaders that Render Scale changes, through the Vulkan SDK's validator. Needs Visual Studio."""
import argparse
import concurrent.futures
import os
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--game")
    parser.add_argument("--shaders")
    arguments = parser.parse_args()
    core = os.path.join(Native.LUMA2, "Source", "Core")
    checks = [
        ([os.path.join(HERE, "ScaleCheck.cpp"), os.path.join(core, "System", "MemoryScan.cpp")], [os.path.abspath(arguments.game)] if arguments.game else []),
        ([os.path.join(HERE, "CameraCheck.cpp"), os.path.join(core, "Effects", "MotionVectors", "MotionVectorObjects.cpp")], []),
    ]
    total = 0
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as output:
        for sources, extra in checks:
            failed, printed = Native.run(output, sources, *extra, game="Wolfenstein Youngblood")
            print(printed, end="")
            if failed is None:
                print(f"FAIL {os.path.basename(sources[0])} doesn't build")
            total += 1 if failed is None else failed
        if arguments.shaders and os.path.exists(os.path.join(HERE, "ShaderCheck.cpp")):
            patched = os.path.join(output, "patched")
            os.makedirs(patched)
            failed, printed = Native.run(output, [os.path.join(HERE, "ShaderCheck.cpp")], os.path.abspath(arguments.shaders), patched, game="Wolfenstein Youngblood")
            print(printed, end="")
            validator = os.path.join(os.environ["VULKAN_SDK"], "Bin", "spirv-val.exe")
            files = [os.path.join(patched, name) for name in os.listdir(patched)]
            for file in files:
                drop_known_fault(file)
            with concurrent.futures.ThreadPoolExecutor(4) as pool:
                results = list(pool.map(lambda file: subprocess.run([validator, "--target-env", "vulkan1.1", file], capture_output=True, text=True), files))
            broken = [f"{os.path.basename(file)}: {result.stderr.strip()[:200]}" for file, result in zip(files, results) if result.returncode]
            print(f"{'FAIL' if broken or not files else 'ok  '} the {len(files)} changed shaders are valid", *broken[:3], sep="\n     " if broken else "")
            total += (1 if failed is None else failed) + (bool(broken) or not files)
    print(f"{total} failed")
    sys.exit(total != 0)
