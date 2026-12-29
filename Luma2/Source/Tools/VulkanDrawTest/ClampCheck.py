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
                {(SATURATE, 15): (2, 0, 0, 0), (UNORM8, 15): (2, 0, 2, 0), (BLEND_INPUT, 15): (2, 2, 0, 4), (FLOOR, 15): (2, 0, 0, 0), (SATURATE, 7): (2, 0, 0, 2),
                 (BLEND_INPUT, 7): (0, 2, 0, 2), (BLEND_INPUT, 8): (2, 0, 0, 2), (SATURATE, 0): NOTHING}),
    "array": (HEAD + "layout(location = 0) out vec4 targets[2]; void main() { targets[0] = color; targets[1] = color * 2.0; }", {(SATURATE, 15): (1, 0, 0, 0), (BLEND_INPUT, 15): (1, 1, 0, 2)}),
    "components": (HEAD + "layout(location = 0) out vec2 first; layout(location = 0, component = 3) out float last; void main() { first = color.xy; last = color.w; }",
                   {(SATURATE, 15): (2, 0, 0, 0), (BLEND_INPUT, 15): (1, 1, 0, 0), (FLOOR, 2): (1, 0, 0, 1), (SATURATE, 4): NOTHING}),
    "dual": (HEAD + "layout(location = 0, index = 0) out vec4 target; layout(location = 0, index = 1) out vec4 factor; void main() { target = color; factor = color; }", {(SATURATE, 15): (1, 0, 0, 0)}),
    "second": (HEAD + "layout(location = 1) out vec4 target; void main() { target = color; }", {(SATURATE, 15): NOTHING}),
    "two targets": (HEAD + "layout(location = 0) out vec4 first; layout(location = 1) out vec4 second; layout(location = 3) out vec4 normal; void main() { first = color; second = color * 2.0; normal = -color; }",
                    {(FLOOR, 15): (1, 0, 0, 0), (FLOOR, 15, 2): (1, 0, 0, 0), (FLOOR, 15, 3): (2, 0, 0, 0), (FLOOR, 15, 11): (3, 0, 0, 0), (FLOOR, 15, 4): NOTHING}),
    "integer": (HEAD + "layout(location = 0) out uvec4 target; void main() { target = uvec4(color); }", {(SATURATE, 15): NOTHING}),
    "half": (HEAD.replace("\n", "\n#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require\n#extension GL_EXT_shader_16bit_storage : require\n", 1) +
             "layout(location = 0) out f16vec4 target; void main() { target = f16vec4(color); }", {(UNORM8, 15): (1, 0, 1, 0)}),
    "library": (HEAD + "layout(location = 0) out vec4 target; void main() { target = floor(color); }", {(SATURATE, 15): (1, 0, 1, 0)}),
    "vertex": ("#version 460\nlayout(location = 0) out vec4 target; void main() { target = vec4(1.0); gl_Position = target; }", {(SATURATE, 15): NOTHING}),
}

VARYINGS = HEAD + "layout(location = 2) in float alpha; layout(location = 0) out vec4 target; void main() { target = vec4(color.rgb, alpha); }"
# Shaders whose color is replaced: by the kind of the replacement and its number, whether it can be
REPLACED = {
    "returns": (CASES["returns"][0], {("mask", 0): True, ("mask", 1): True, ("mask", 2): True, ("mask", 3): True, ("motion", 1): True, ("motion", 0): False}),
    "varyings": (VARYINGS, {("motion", 3): True, ("motion", 2): False}),
    "dual": (CASES["dual"][0], {("mask", 0): True, ("motion", 4): True}),
    "half": (CASES["half"][0], {("mask", 1): True, ("mask", 3): True, ("motion", 1): True}),
    "two components": (HEAD + "layout(location = 0) out vec2 target; void main() { target = color.xy; }", {("mask", 0): False, ("motion", 1): False}),
}


R11F, RGBA16F = 8, 2  # SpvImageFormat
STORAGE = "#version 460\nlayout(local_size_x = 8, local_size_y = 8) in;\nlayout(binding = 0) uniform sampler2D source;\n"
# Compute shaders whose storage images lose their format: by the format, the writes that are clamped, None for one without such an image
STORED = {
    "one image": (STORAGE + "layout(binding = 1, r11f_g11f_b10f) uniform image2D target; void main() { imageStore(target, ivec2(gl_GlobalInvocationID.xy), texelFetch(source, ivec2(0), 0)); }",
                  {R11F: 1, RGBA16F: NOTHING}),
    "two formats": (STORAGE + """layout(binding = 1, r11f_g11f_b10f) uniform image2D target; layout(binding = 2, rgba16f) uniform image2D other;
void main() { const vec4 color = max(texelFetch(source, ivec2(0), 0), 0.5); imageStore(target, ivec2(0), color); imageStore(other, ivec2(0), color); imageStore(target, ivec2(1), vec4(0.0)); }""",
                    {R11F: 2, RGBA16F: 0}),
    "array, read back": (STORAGE + """layout(binding = 1, r11f_g11f_b10f) uniform image2D targets[2];
void store(int index, vec4 color) { imageStore(targets[index], ivec2(index), color + imageLoad(targets[1 - index], ivec2(0))); }
void main() { store(0, vec4(1.0)); store(1, texelFetch(source, ivec2(0), 0)); }""", {R11F: 1}),
    "read only": (STORAGE + "layout(binding = 1, r11f_g11f_b10f) uniform readonly image2D target; layout(binding = 2) buffer Result { vec4 result; }; void main() { result = imageLoad(target, ivec2(0)); }", {R11F: 0}),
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
        for (clamp, components, *locations), counts in wanted.items():
            result = subprocess.run([exe, code, clamped, str(clamp), str(components), *map(str, locations)]).returncode
            title = f"clamp {clamp} of {name}, components {components}" + "".join(f", locations {mask}" for mask in locations)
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
    file = os.path.join(folder, "replace.frag")
    for name, (source, wanted) in REPLACED.items():
        with open(file, "w") as out:
            out.write(source)
        # From SPIR-V 1.4 on, an entry point lists its inputs with all other variables
        for environment in ("vulkan1.1", "vulkan1.3"):
            made = run("glslang.exe", "-V", "-g0", "--target-env", environment, "-o", code, file)
            for (what, number), can in wanted.items():
                title = f"{what} {number} in place of the color: {name}, {environment}"
                result = subprocess.run([exe, code, clamped, what, str(number)]).returncode
                if made.returncode or not can or result:
                    check(title if can else title + ": refused", made.returncode == 0 and result == (0 if can else 2), (result, made.stdout))
                    continue
                valid = run("spirv-val.exe", "--target-env", environment, clamped)
                text = run("spirv-dis.exe", clamped).stdout
                inputs = [int(at) for at in re.findall(r"OpDecorate %\w+ Location (\d+)", text)]
                check(title, valid.returncode == 0 and (what == "mask" or (number in inputs and number + 1 in inputs and "OpFSub" in text)), (valid.stdout, inputs))
    file = os.path.join(folder, "storage.comp")
    for name, (source, wanted) in STORED.items():
        with open(file, "w") as out:
            out.write(source)
        made = run("glslang.exe", "-V", "--target-env", "vulkan1.1", "-o", code, file)
        for image_format, count in wanted.items():
            result = subprocess.run([exe, code, clamped, "storage", str(image_format)]).returncode
            title = f"storage images without format {image_format}: {name}"
            if made.returncode or count is NOTHING or result:
                check(title, made.returncode == 0 and result == (2 if count is NOTHING else 0), (result, made.stdout))
                continue
            valid = run("spirv-val.exe", "--target-env", "vulkan1.1", clamped)
            text = run("spirv-dis.exe", clamped).stdout
            written = re.findall(r"= OpExtInst %v4float %\w+ NClamp %\w+ (%\w+) (%\w+)\n\s+OpImageWrite", text)
            limits = {re.sub(r"\s+", " ", re.search(rf"{limit} = OpConstantComposite %v4float (.+)", text).group(1)) for pair in written for limit in pair}
            check(title, valid.returncode == 0 and len(written) == count and len(limits) == (2 if count else 0) and all(re.fullmatch(r"(%float_(0|65024)(_\d+)? ){3}%float_1(_\d+)?", limit) for limit in limits), (valid.stdout, written, limits))
    with open(file, "w") as out:
        out.write(STORED["two formats"][0])
    run("glslang.exe", "-V", "--target-env", "vulkan1.1", "-o", code, file)
    result = subprocess.run([exe, code, clamped, "storage", str(R11F), "0"]).returncode
    valid, text = run("spirv-val.exe", "--target-env", "vulkan1.1", clamped), run("spirv-dis.exe", clamped).stdout
    check("storage images without a format or its range", result == 0 and valid.returncode == 0 and "R11f" not in text and "NClamp" not in text, (result, valid.stdout))
    with open(code, "rb") as whole:
        words = whole.read()
    with open(code, "wb") as cut:
        cut.write(words[:-6])
    check("a module that is cut short: nothing to do", subprocess.run([exe, code, clamped, "0", "15"]).returncode == 2)
    print(f"  {failures} failures")
    return failures


if __name__ == "__main__":
    sys.exit(1 if main(*sys.argv[1:]) else 0)
