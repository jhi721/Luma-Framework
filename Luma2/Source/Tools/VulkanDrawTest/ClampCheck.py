"""Checks the clamp of SPIR-V outputs on shaders no HLSL makes, with the Vulkan SDK's validator. No GPU. Run.py calls it.

Usage: ClampCheck.py <ClampTest.exe> <folder for its files>
"""
import os
import re
import subprocess
import sys

BIN = os.path.join(os.environ["VULKAN_SDK"], "Bin")
SATURATE, UNORM8, BLEND_INPUT, FLOOR = range(4)
NOTHING = None
HEAD = "#version 460\nlayout(location = 0) in vec4 color;\n"
# The source, then per clamp and components the calls in the entry point: NClamp, NMax, Floor and shuffles
CASES = {
    "returns": (HEAD + """layout(location = 0) out vec4 target;
void add(float value) { if (value > 2.0) return; target += value; }
void main() { target = color; if (color.x > 0.5) return; if (color.y > 0.5) discard; add(color.z); }""",
                {(SATURATE, 15): (2, 0, 0, 0), (UNORM8, 15): (2, 0, 2, 0), (BLEND_INPUT, 15): (2, 2, 0, 4), (FLOOR, 15): (0, 2, 0, 0), (SATURATE, 7): (2, 0, 0, 2),
                 (BLEND_INPUT, 7): (0, 2, 0, 2), (BLEND_INPUT, 8): (2, 0, 0, 2), (SATURATE, 0): NOTHING}),
    "array": (HEAD + "layout(location = 0) out vec4 targets[2]; void main() { targets[0] = color; targets[1] = color * 2.0; }", {(SATURATE, 15): (1, 0, 0, 0), (BLEND_INPUT, 15): (1, 1, 0, 2)}),
    "components": (HEAD + "layout(location = 0) out vec2 first; layout(location = 0, component = 3) out float last; void main() { first = color.xy; last = color.w; }",
                   {(SATURATE, 15): (2, 0, 0, 0), (BLEND_INPUT, 15): (1, 1, 0, 0), (FLOOR, 2): (0, 1, 0, 1), (SATURATE, 4): NOTHING}),
    "dual": (HEAD + "layout(location = 0, index = 0) out vec4 target; layout(location = 0, index = 1) out vec4 factor; void main() { target = color; factor = color; }", {(SATURATE, 15): (1, 0, 0, 0)}),
    "second": (HEAD + "layout(location = 1) out vec4 target; void main() { target = color; }", {(SATURATE, 15): NOTHING}),
    "integer": (HEAD + "layout(location = 0) out uvec4 target; void main() { target = uvec4(color); }", {(SATURATE, 15): NOTHING}),
    "half": (HEAD.replace("\n", "\n#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require\n#extension GL_EXT_shader_16bit_storage : require\n", 1) +
             "layout(location = 0) out f16vec4 target; void main() { target = f16vec4(color); }", {(UNORM8, 15): (1, 0, 1, 0)}),
    "library": (HEAD + "layout(location = 0) out vec4 target; void main() { target = floor(color); }", {(SATURATE, 15): (1, 0, 1, 0)}),
    "vertex": ("#version 460\nlayout(location = 0) out vec4 target; void main() { target = vec4(1.0); gl_Position = target; }", {(SATURATE, 15): NOTHING}),
}


def run(tool, *arguments):
    return subprocess.run([os.path.join(BIN, tool), *arguments], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")


def main(exe, folder):
    failures = 0

    def check(name, passed, detail=""):
        nonlocal failures
        failures += not passed
        print(f"  {'ok  ' if passed else 'FAIL'} {name}{'' if passed else f': {detail}'}")

    os.makedirs(folder, exist_ok=True)
    code, clamped = os.path.join(folder, "clamp.spv"), os.path.join(folder, "clamped.spv")
    for name, (source, wanted) in CASES.items():
        file = os.path.join(folder, f"clamp.{'vert' if name == 'vertex' else 'frag'}")
        with open(file, "w") as out:
            out.write(source)
        made = run("glslang.exe", "-V", "--target-env", "vulkan1.1", "-o", code, file)
        if made.returncode:
            check(name, False, made.stdout)
            continue
        for (clamp, components), counts in wanted.items():
            result = subprocess.run([exe, code, clamped, str(clamp), str(components)]).returncode
            title = f"clamp {clamp} of {name}, components {components}"
            if counts is NOTHING:
                check(f"{title}: nothing to do", result == 2, result)
                continue
            if result:
                check(title, False, result)
                continue
            valid = run("spirv-val.exe", "--target-env", "vulkan1.1", clamped)
            text = run("spirv-dis.exe", clamped).stdout
            found = tuple(len(re.findall(pattern, text)) for pattern in ("NClamp", "NMax", r" Floor ", "OpVectorShuffle"))
            before = len(re.findall("OpVectorShuffle", run("spirv-dis.exe", code).stdout))
            check(title, valid.returncode == 0 and found[:3] == counts[:3] and found[3] - before == counts[3], (valid.stdout, found, before))
    with open(code, "rb") as whole:
        words = whole.read()
    with open(code, "wb") as cut:
        cut.write(words[:-6])
    check("a module that is cut short: nothing to do", subprocess.run([exe, code, clamped, "0", "15"]).returncode == 2)
    print(f"  {failures} failures")
    return failures


if __name__ == "__main__":
    sys.exit(1 if main(*sys.argv[1:]) else 0)
