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


R11F, RGBA16F, RGBA8, RGB10A2 = 8, 2, 4, 11  # SpvImageFormat
UPGRADED = R11F, RGBA8, RGB10A2  # Those of a game whose swapchain is upgraded too
STORAGE = "#version 460\nlayout(local_size_x = 8, local_size_y = 8) in;\nlayout(binding = 0) uniform sampler2D source;\n"
# Compute shaders whose storage images lose their format: by the format or formats, the writes that are clamped, None for one without such an image. The r11f images are
# the ones named target...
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
    # Without their formats, these images have the same type
    "same shape": (STORAGE + """layout(binding = 1, rgba8) uniform image2D other; layout(binding = 2, r11f_g11f_b10f) uniform image2D target; layout(binding = 3, rgb10_a2) uniform image2D others;
void main() { const vec4 color = texelFetch(source, ivec2(0), 0); imageStore(other, ivec2(0), color); imageStore(target, ivec2(0), color); imageStore(others, ivec2(0), color); imageStore(target, ivec2(1), color + imageLoad(other, ivec2(1))); }""",
                   {UPGRADED: 2, R11F: 2, RGBA8: 0}),
    "same shape, target first": (STORAGE + """layout(binding = 1, r11f_g11f_b10f) uniform image2D target; layout(binding = 2, rgba8) uniform image2D other;
void main() { const vec4 color = texelFetch(source, ivec2(0), 0); imageStore(target, ivec2(0), color); imageStore(other, ivec2(0), color); }""", {UPGRADED: 1}),
    "one without a format": (STORAGE.replace("\n", "\n#extension GL_EXT_shader_image_load_formatted : require\n", 1) + """layout(binding = 1) uniform image2D other; layout(binding = 2, rgba8) uniform image2D others; layout(binding = 3, r11f_g11f_b10f) uniform image2D target;
void main() { const vec4 color = texelFetch(source, ivec2(0), 0); imageStore(other, ivec2(0), color); imageStore(others, ivec2(0), color); imageStore(target, ivec2(0), color); }""",
                             {UPGRADED: 1, R11F: 1, RGBA8: 0}),
    "arrays": (STORAGE.replace("\n", "\n#extension GL_EXT_nonuniform_qualifier : require\n", 1) + """layout(set = 1, binding = 1, r11f_g11f_b10f) uniform image2D targets[2]; layout(set = 2, binding = 2, rgba8) uniform image2D others[2];
layout(set = 3, binding = 3, rgba8) uniform image2D other_open[]; layout(set = 4, binding = 4, r11f_g11f_b10f) uniform image2D target_open[];
void main() { const vec4 color = texelFetch(source, ivec2(0), 0); const uint at = gl_GlobalInvocationID.x; imageStore(targets[at], ivec2(0), color); imageStore(others[at], ivec2(0), color);
imageStore(other_open[at], ivec2(0), color); imageStore(target_open[at], ivec2(0), color); }""", {UPGRADED: 2}),
    "other shapes": (STORAGE + """layout(binding = 1, r11f_g11f_b10f) uniform image2D target; layout(binding = 2, rgba8) uniform image3D other;
void main() { const vec4 color = texelFetch(source, ivec2(0), 0); imageStore(target, ivec2(0), color); imageStore(other, ivec3(0), color); }""", {UPGRADED: 1}),
}
# Images that functions take by value, so that the functions' types become the same too. The ids of the types that go, 7 and 1, are also a constant, a storage class and
# a function control, and they have names.
PASSED = """OpCapability Shader
OpCapability StorageImageExtendedFormats
OpMemoryModel Logical GLSL450
OpEntryPoint GLCompute %main "main"
OpExecutionMode %main LocalSize 1 1 1
OpName %7 "removed_image"
OpName %1 "removed_function"
OpName %target "target"
OpName %other "other"
OpDecorate %first DescriptorSet 0
OpDecorate %first Binding 0
OpDecorate %second DescriptorSet 0
OpDecorate %second Binding 1
%void = OpTypeVoid
%float = OpTypeFloat 32
%int = OpTypeInt 32 1
%v2int = OpTypeVector %int 2
%v4float = OpTypeVector %float 4
%image = OpTypeImage %float 2D 0 0 0 2 Rgba8
%7 = OpTypeImage %float 2D 0 0 0 2 R11fG11fB10f
%pointer = OpTypePointer UniformConstant %image
%pointer_7 = OpTypePointer UniformConstant %7
%local = OpTypePointer Function %int
%entry = OpTypeFunction %void
%function = OpTypeFunction %void %image
%1 = OpTypeFunction %void %7
%seven = OpConstant %int 7
%at = OpConstantComposite %v2int %seven %seven
%value = OpConstant %float 2
%color = OpConstantComposite %v4float %value %value %value %value
%first = OpVariable %pointer UniformConstant
%second = OpVariable %pointer_7 UniformConstant
%store_other = OpFunction %void Inline %function
%other = OpFunctionParameter %image
%label = OpLabel
OpImageWrite %other %at %color
OpReturn
OpFunctionEnd
%store_target = OpFunction %void Inline %1
%target = OpFunctionParameter %7
%label_1 = OpLabel
OpImageWrite %target %at %color
OpReturn
OpFunctionEnd
%main = OpFunction %void None %entry
%label_2 = OpLabel
%variable = OpVariable %local Function
OpStore %variable %seven
%loaded = OpLoad %image %first
%loaded_7 = OpLoad %7 %second
%call = OpFunctionCall %void %store_other %loaded
%call_7 = OpFunctionCall %void %store_target %loaded_7
OpReturn
OpFunctionEnd
"""
# By pointer: the functions' types stay apart, as pointers can be the same
POINTED = PASSED
for by_value, by_pointer in (("OpTypeFunction %void %image", "OpTypeFunction %void %pointer"), ("OpTypeFunction %void %7", "OpTypeFunction %void %pointer_7"),
                             ("%other = OpFunctionParameter %image\n%label = OpLabel", "%other = OpFunctionParameter %pointer\n%label = OpLabel\n%read = OpLoad %image %other"),
                             ("%target = OpFunctionParameter %7\n%label_1 = OpLabel", "%target = OpFunctionParameter %pointer_7\n%label_1 = OpLabel\n%read_7 = OpLoad %7 %target"),
                             ("OpImageWrite %other", "OpImageWrite %read"), ("OpImageWrite %target", "OpImageWrite %read_7"), ("%loaded = OpLoad %image %first\n%loaded_7 = OpLoad %7 %second\n", ""),
                             ("%store_other %loaded", "%store_other %first"), ("%store_target %loaded_7", "%store_target %second")):
    POINTED = POINTED.replace(by_value, by_pointer)
# A decoration group with a type that goes among its targets, and two sampled images of one type
GROUPED = PASSED
for before, after in (("OpDecorate %first DescriptorSet 0\n", ""), ("OpDecorate %second DescriptorSet 0\n", "OpDecorate %group DescriptorSet 0\n%group = OpDecorationGroup\nOpGroupDecorate %group %first %7 %second\n"),
                      ("%pointer =", "%read = OpTypeImage %float 2D 0 0 0 1 Unknown\n%read_1 = OpTypeImage %float 2D 0 0 0 1 Unknown\n%sampled = OpTypeSampledImage %read\n%sampled_1 = OpTypeSampledImage %read_1\n"
                                      "%pointer_sampled = OpTypePointer UniformConstant %sampled_1\n%pointer ="),
                      ("%store_other = OpFunction", "%third = OpVariable %pointer_sampled UniformConstant\n%store_other = OpFunction"), ("OpDecorate %first Binding 0", "OpDecorate %third DescriptorSet 0\nOpDecorate %third Binding 2\nOpDecorate %first Binding 0"),
                      ("%call =", "%loaded_1 = OpLoad %sampled_1 %third\n%call =")):
    assert before in GROUPED
    GROUPED = GROUPED.replace(before, after)
# A copy of the image and one that a function returns
RETURNED = PASSED
for before, after in (('OpName %other "other"\n', 'OpName %other "other"\nOpName %target_returned "target_returned"\nOpName %target_copied "target_copied"\n'),
                      ("%1 = OpTypeFunction %void %7", "%1 = OpTypeFunction %void %7\n%getter = OpTypeFunction %7"),
                      ("%main = OpFunction", "%get = OpFunction %7 None %getter\n%label_3 = OpLabel\n%got = OpLoad %7 %second\nOpReturnValue %got\nOpFunctionEnd\n%main = OpFunction"),
                      ("%call_7 =", "%target_returned = OpFunctionCall %7 %get\nOpImageWrite %target_returned %at %color\n%target_copied = OpCopyObject %7 %loaded_7\nOpImageWrite %target_copied %at %color\n%call_7 =")):
    assert before in RETURNED
    RETURNED = RETURNED.replace(before, after)
# An image out of an array that is loaded whole
EXTRACTED = PASSED
for before, after in (('OpName %other "other"\n', 'OpName %other "other"\nOpName %target_extracted "target_extracted"\n'),
                      ("%pointer = OpTypePointer UniformConstant %image\n%pointer_7 = OpTypePointer UniformConstant %7\n",
                       "%two = OpConstant %int 2\n%images = OpTypeArray %image %two\n%images_7 = OpTypeArray %7 %two\n%pointer = OpTypePointer UniformConstant %images\n%pointer_7 = OpTypePointer UniformConstant %images_7\n"),
                      ("%loaded = OpLoad %image %first\n%loaded_7 = OpLoad %7 %second\n",
                       "%array = OpLoad %images %first\n%array_7 = OpLoad %images_7 %second\n%loaded = OpCompositeExtract %image %array 0\n%loaded_7 = OpCompositeExtract %7 %array_7 0\n"
                       "%target_extracted = OpCompositeExtract %7 %array_7 1\nOpImageWrite %target_extracted %at %color\n")):
    assert before in EXTRACTED
    EXTRACTED = EXTRACTED.replace(before, after)
# The name of the r11f images' type has the other image's id as its only word
NAMED = PASSED.replace("%other", "%36").replace("removed_image", "$")
SIZED = PASSED.replace("OpMemoryModel", 'OpCapability DescriptorHeapEXT\nOpExtension "SPV_EXT_descriptor_heap"\nOpExtension "SPV_KHR_untyped_pointers"\nOpMemoryModel').replace("%entry =", "%size = OpConstantSizeOfEXT %int %7\n%entry =")
# Writes of 3 components, with and without a type of 4 in the module
THREE = """[[vk::image_format("r11g11b10f")]] RWTexture2D<float3> target : register(u0);
#ifdef OTHER
[[vk::image_format("rgba8")]] RWTexture2D<float4> other : register(u1);
#endif
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
   target[id.xy] = float3(id) - 1.0;
   target[id.xy + 1] = 0.5;
#ifdef OTHER
   other[id.xy] = float4(id, 2.0);
#endif
}
"""


def run(tool, *arguments):
    return subprocess.run([os.path.join(BIN, tool), *arguments], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")


def get_written(text):
    """The names of the images a disassembled module writes to, the clamped writes' and the others'"""
    sources = dict(re.findall(r"(%\w+) = Op(?:Load|AccessChain) %\w+ (%\w+)", text))
    clamped, plain = [], []
    for before, image in re.findall(r"(.*)\n\s+OpImageWrite (%\w+)", text):
        while image in sources:
            image = sources[image]
        (clamped if "NClamp" in before else plain).append(image)
    return clamped, plain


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
        for formats, count in wanted.items():
            formats = formats if isinstance(formats, tuple) else (formats,)
            listed = ",".join(map(str, formats))
            result = subprocess.run([exe, code, clamped, "storage", listed]).returncode
            title = f"storage images without format {listed}: {name}"
            if made.returncode or count is NOTHING or result:
                check(title, made.returncode == 0 and result == (2 if count is NOTHING else 0), (result, made.stdout))
                continue
            valid = run("spirv-val.exe", "--target-env", "vulkan1.1", clamped)
            text = run("spirv-dis.exe", clamped).stdout
            written = re.findall(r"= OpExtInst %v4float %\w+ NClamp %\w+ (%\w+) (%\w+)\n\s+OpImageWrite", text)
            limits = {re.sub(r"\s+", " ", re.search(rf"{limit} = OpConstantComposite %v4float (.+)", text).group(1)) for pair in written for limit in pair}
            check(title, valid.returncode == 0 and len(written) == count and len(limits) == (2 if count else 0) and all(re.fullmatch(r"(%float_(0|65024)(_\d+)? ){3}%float_1(_\d+)?", limit) for limit in limits), (valid.stdout, written, limits))
            targets, others = get_written(text)
            left = [name for number, name in ((R11F, "R11fG11fB10f"), (RGBA16F, "Rgba16f"), (RGBA8, "Rgba8"), (RGB10A2, "Rgb10A2")) if number in formats and re.search(rf"OpTypeImage .* {name}\b", text)]
            check(f"{title}: only the r11f images' writes are clamped", not left and all(name.startswith("%target") for name in targets) and
                  (R11F not in formats or not any(name.startswith("%target") for name in others)), (targets, others, left))
    for name in ("two formats", "same shape"):
        with open(file, "w") as out:
            out.write(STORED[name][0])
        run("glslang.exe", "-V", "--target-env", "vulkan1.1", "-o", code, file)
        result = subprocess.run([exe, code, clamped, "storage", ",".join(map(str, UPGRADED)), "0"]).returncode
        valid, text = run("spirv-val.exe", "--target-env", "vulkan1.1", clamped), run("spirv-dis.exe", clamped).stdout
        check(f"storage images without a format or its range: {name}", result == 0 and valid.returncode == 0 and "R11f" not in text and "NClamp" not in text, (result, valid.stdout))
    file = os.path.join(folder, "passed.spvasm")
    TARGET, RETURNS = ["%target"], ["%target", "%target_returned", "%target_copied"]
    # The images' and the functions' types that stay, the names of those that go, and the clamped writes
    for name, source, formats, image_types, function_types, names, targets in (
            ("value", PASSED, UPGRADED, 1, 2, 0, TARGET), ("value, no two of one type", PASSED, (R11F,), 2, 3, 2, TARGET), ("pointer", POINTED, UPGRADED, 1, 3, 1, TARGET),
            ("value, returned and copied", RETURNED, UPGRADED, 1, 3, 0, RETURNS), ("value, returned and copied, no two of one type", RETURNED, (R11F,), 2, 4, 2, RETURNS),
            ("value, with a decoration group and sampled images", GROUPED, UPGRADED, 2, 2, 0, TARGET),
            ("value, out of an array", EXTRACTED, UPGRADED, 1, 2, 0, ["%target", "%target_extracted"]), ("value, with an id in a name", NAMED, UPGRADED, 1, 2, 0, TARGET),
            ("value, with a type's size", SIZED, UPGRADED, 1, 2, 0, TARGET)):
        with open(file, "w") as out:
            out.write(source)
        made = run("spirv-as.exe", "--target-env", "vulkan1.1", "--preserve-numeric-ids", "-o", code, file)
        result = subprocess.run([exe, code, clamped, "storage", ",".join(map(str, formats))]).returncode
        valid, text = run("spirv-val.exe", "--target-env", "vulkan1.1", clamped), run("spirv-dis.exe", clamped).stdout
        # The variables stay in the group
        grouped = [text.count("OpTypeSampledImage"), [len(ids.split()) for ids in re.findall(r"OpGroupDecorate %\w+ (.+)", text)]] == ([1, [2]] if source is GROUPED else [0, []])
        kept = [len(re.findall(part, text)) for part in ("OpTypeImage", "OpTypeFunction", r"OpConstant %int 7\n", "OpTypePointer Function", "OpFunction %void Inline", "OpName .*removed_")]
        check(f"storage images passed by {name}", made.returncode == 0 and result == 0 and valid.returncode == 0 and get_written(text) == (targets, ["%other"]) and grouped and
              kept == [image_types, function_types, 1, 1, 2, names], (made.stdout, result, valid.stdout, get_written(text), grouped, kept))
    file = os.path.join(folder, "three.hlsl")
    with open(file, "w") as out:
        out.write(THREE)
    for options, others in (([], []), (["-D", "OTHER"], ["%other"])):
        made = run("dxc.exe", "-nologo", "-spirv", "-T", "cs_6_0", "-E", "main", *options, "-Fo", code, file)
        for keeps_range in (1, 0):
            result = subprocess.run([exe, code, clamped, "storage", ",".join(map(str, UPGRADED)), str(keeps_range)]).returncode
            valid, text = run("spirv-val.exe", "--target-env", "vulkan1.1", clamped), run("spirv-dis.exe", clamped).stdout
            types = dict(re.findall(r"(%\w+) = Op\w+ (%\w+)", text))
            texels = [types.get(texel) for texel in re.findall(r"OpImageWrite %\w+ %\w+ (%\w+)", text)]
            widened = len(re.findall(r"OpCompositeConstruct %v4float %\w+ %float_1(?:_\d+)?\n", text))
            written = (["%target"] * 2, others) if keeps_range else ([], ["%target"] * 2 + others)
            check(f"storage images written with 3 components{', and one with 4' if others else ''}{'' if keeps_range else ', without the range'}", made.returncode == 0 and result == 0 and valid.returncode == 0 and
                  get_written(text) == written and set(texels) == {"%v4float"} and widened == 2, (made.stdout, result, valid.stdout, get_written(text), texels, widened))
    file = os.path.join(folder, "passed.spvasm")
    with open(file, "w") as out:
        out.write(PASSED.replace("OpMemoryModel", 'OpCapability UntypedPointersKHR\nOpExtension "SPV_KHR_untyped_pointers"\nOpMemoryModel').replace("%entry =", "%untyped = OpTypeUntypedPointerKHR Uniform\n%entry ="))
    made = run("spirv-as.exe", "--target-env", "vulkan1.1", "--preserve-numeric-ids", "-o", code, file)
    result = subprocess.run([exe, code, clamped, "storage", ",".join(map(str, UPGRADED))]).returncode
    check("storage images of one type with untyped pointers: refused", made.returncode == 0 and result == 1, (made.stdout, result))
    with open(code, "rb") as whole:
        words = whole.read()
    with open(code, "wb") as cut:
        cut.write(words[:-6])
    check("a module that is cut short: nothing to do", subprocess.run([exe, code, clamped, "0", "15"]).returncode == 2)
    print(f"  {failures} failures")
    return failures


if __name__ == "__main__":
    sys.exit(1 if main(*sys.argv[1:]) else 0)
