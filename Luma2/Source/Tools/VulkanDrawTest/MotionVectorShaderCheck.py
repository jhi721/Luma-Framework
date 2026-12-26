"""Checks the patch that runs a vertex shader twice, with the Vulkan SDK's validator. No GPU. Run.py calls it.

Usage: MotionVectorShaderCheck.py <MotionVectorShaderTest.exe> <folder for its files> [<folder with more SPIR-V vertex shaders, as games' dumps>...]
"""
import glob
import os
import re
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

BIN = os.path.join(os.environ["VULKAN_SDK"], "Bin")
G = "#version 460\nlayout(location = 0) in vec3 position;\n"
REFERENCES = G.replace("\n", "\n#extension GL_EXT_buffer_reference : require\n#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n", 1)
WORLD = "layout(set = 0, binding = 1) uniform World { mat4 world; } object;\n"
MAIN = "void main() { gl_Position = "
# The source, then what both ways print after "ok" but for the locations' shift, or why both are refused
GLSL = {
    "uniform": (G + WORLD + MAIN + "object.world * vec4(position, 1.0); }", "locations=1 push=0 texel=0 index=0 buffers=0.1u>2,"),
    "push": (G + "layout(push_constant) uniform Push { layout(offset = 16) mat4 world; float bias[2]; } push;\n" + MAIN + "push.world * vec4(position * push.bias[1], 1.0); }",
             "locations=1 push=1 texel=0 index=0 buffers= floats=16:64 floats=84:4"),
    "push_parts": (G + "layout(push_constant) uniform Push { vec2 place; mat4 world; layout(row_major) mat4 rows; mat4 list[2]; } push;\n" + MAIN +
                   "vec4(push.world[3].xyz + push.rows[2].xyz, push.place.y + push.rows[3].z) + push.list[1] * vec4(position, 1.0); }",
                   "locations=1 push=1 texel=0 index=0 buffers= floats=64:16 floats=88:52 floats=4:4 floats=124:4 floats=208:64"),
    "skinned": (G + "layout(location = 2) in uvec4 bones; layout(location = 3) in vec4 weights;\nlayout(set = 1, binding = 4) readonly buffer Bones { mat3x4 bones[]; } palette;\n" + WORLD +
                """vec3 skin(mat3x4 bone, vec3 at) { return vec4(at, 1.0) * bone; }
void main() { vec3 at = vec3(0.0); for (int i = 0; i < 4; i++) { if (weights[i] == 0.0) continue; at += skin(palette.bones[bones[i] + gl_InstanceIndex * 64], position) * weights[i]; }
gl_Position = object.world * vec4(at, 1.0); }""", "locations=d push=0 texel=0 index=0 buffers=1.4s>10,0.1u>2,"),
    "attributes": ("#version 460\nlayout(location = 1) in mat4 world; layout(location = 0, component = 0) in vec2 first; layout(location = 0, component = 2) in vec2 last;\n"
                   "layout(location = 0) out vec4 color; layout(location = 3) out Block { vec3 normal; flat uint id; } result; out float gl_ClipDistance[2]; invariant gl_Position;\n"
                   "layout(constant_id = 7) const float SIZE = 2.0; vec4 kept = vec4(1.0);\nvoid main() { kept += world[0]; color = kept; result.normal = world[1].xyz; result.id = 1;\n"
                   "gl_ClipDistance[0] = 1.0; gl_ClipDistance[1] = first.x; gl_PointSize = 1.0; switch (int(first.x)) { case 0: kept.x = 2.0; case 5: kept.y = SIZE; break; default: return; }\n"
                   "gl_Position = world * vec4(first, last) + kept; }", "locations=1f push=0 texel=0 index=0 buffers="),
    "outputs": (G + "layout(location = 0) out vec4 color; layout(location = 1) flat out uint id; layout(location = 2) out Block { vec3 normal; float fog; } result; out float gl_ClipDistance[2];\n" + WORLD +
                "void main() { color = vec4(1.0); id = 3; result.normal = position; result.fog = 0.5; gl_ClipDistance[0] = 1.0; gl_ClipDistance[1] = position.x; gl_Position = object.world * vec4(position, 1.0); }",
                "locations=1 push=0 texel=0 index=0 buffers=0.1u>2,"),
    "indices": ("#version 460\nlayout(binding = 0) uniform samplerBuffer texels;\n" + MAIN + "texelFetch(texels, gl_VertexIndex) + float(gl_InstanceIndex); }", "locations=0 push=0 texel=1 index=1 buffers="),
    "texture": (G + "layout(binding = 0) uniform sampler2D heights;\n" + MAIN + "vec4(position + textureLod(heights, position.xy, 0.0).xyz, 1.0); }", "locations=1 push=0 texel=0 index=0 buffers="),
    "writes": (G + "layout(binding = 0) buffer Out { vec4 values[]; } written;\nvoid main() { written.values[gl_VertexIndex] = vec4(1.0); gl_Position = vec4(position, 1.0); }", "it writes to memory"),
    "atomic": (G + "layout(binding = 0) buffer Out { uint value; } written;\nvoid main() { atomicAdd(written.value, 1); gl_Position = vec4(position, 1.0); }", "it writes to memory"),
    "address": (REFERENCES + "layout(buffer_reference, std430) readonly buffer Data { mat4 world; vec3 last; };\n"
                "layout(push_constant) uniform Push { vec4 scale; Data data; } push;\n" + MAIN + "push.data.world * vec4(position + push.data.last, 1.0) * push.scale; }",
                "locations=1 push=1 texel=0 index=0 buffers= address=16:76 floats=0:16"),
    # As DXVK does it on AMD: from a number, in a function of its own, with a block next to it
    "address_number": (REFERENCES + "layout(buffer_reference, std430) readonly buffer Data { vec4 rows[4]; }; layout(buffer_reference, std430) readonly buffer Bones { mat3x4 bones[]; };\n"
                       "layout(location = 1) in uint bone; layout(push_constant) uniform Push { vec2 unused; uint64_t constants[2]; } push;\n"
                       "float row(uint i, vec4 at) { return dot(Data(push.constants[1]).rows[i], at); }\n" + MAIN +
                       "vec4(row(0, vec4(position, 1.0)), row(1, vec4(position, 1.0)), 0.5, 1.0) + vec4(vec4(position, 1.0) * Bones(push.constants[0]).bones[bone], 0.0); }",
                       "locations=3 push=1 texel=0 index=0 buffers= address=8:0 address=16:64"),
    # Without the address and the index
    "address_whole": (REFERENCES + "struct Object { vec4 place; uint64_t data; uint index; mat4 world; }; layout(push_constant) uniform Push { layout(offset = 16) Object object; } push;\n"
                      "void main() { Object object = push.object; gl_Position = object.world * vec4(position, 1.0) + object.place; }",
                      "locations=1 push=1 texel=0 index=0 buffers= floats=16:16 floats=48:64"),
    "address_elsewhere": (REFERENCES + "layout(buffer_reference, std430) readonly buffer Data { mat4 world; };\nlayout(binding = 0) uniform Where { Data data; } where;\n" + MAIN +
                          "where.data.world * vec4(position, 1.0); }", "it reads a buffer by an address that isn't one of its push constants"),
    "address_calculated": (REFERENCES + "layout(buffer_reference, std430) readonly buffer Data { mat4 world; };\nlayout(push_constant) uniform Push { uint64_t data; } push;\n" + MAIN +
                           "Data(push.data + 64).world * vec4(position, 1.0); }", "it reads a buffer by an address that isn't one of its push constants"),
    "address_written": (REFERENCES + "layout(buffer_reference, std430) buffer Data { vec4 value; };\nlayout(push_constant) uniform Push { Data data; } push;\n"
                        "void main() { push.data.value = vec4(1.0); gl_Position = vec4(position, 1.0); }", "it writes to memory"),
    "layer": (G.replace("\n", "\n#extension GL_ARB_shader_viewport_layer_array : require\n", 1) + "void main() { gl_Layer = 1; gl_Position = vec4(position, 1.0); }", "it chooses the layer"),
    "views": (G.replace("\n", "\n#extension GL_EXT_multiview : require\n", 1) + MAIN + "vec4(position, 1.0 + gl_ViewIndex); }", "it draws several views"),
    "array": (G + "layout(binding = 0) uniform World { mat4 world; } objects[2];\n" + MAIN + "objects[1].world * vec4(position, 1.0); }", "an array of buffers"),
    "double": ("#version 460\nlayout(location = 0) in dvec3 position;\n" + MAIN + "vec4(position, 1.0); }", "a vertex attribute of 64 bits"),
    "nowhere": (G + "layout(location = 0) out vec3 color; void main() { color = position; }", "it writes no position"),
    "many": (G + "".join(f"layout(binding = {i}) uniform World{i} {{ vec4 value; }} object{i};\n" for i in range(9)) + MAIN + " + ".join(f"object{i}.value" for i in range(9)) + "; }",
             "more than 8 uniform buffers"),
}
HLSL = {
    "HlslVS": ("""static float3 moved = 0.0;
cbuffer Camera : register(b0, space1) { row_major float4x4 view_projection; float3 offset; };
struct Instance { float3x4 world; }; StructuredBuffer<Instance> instances : register(t2, space0);
struct Output { float4 position : SV_Position; float3 color : COLOR; float clip : SV_ClipDistance0; };
Output HlslVS(float3 position : POSITION, uint instance : SV_InstanceID, uint vertex : SV_VertexID)
{ Output output; moved += mul(instances[instance].world, float4(position, 1.0)) + offset * (vertex & 1); output.position = mul(view_projection, float4(moved, 1.0));
if (moved.x > 2.0) output.position.x = 0.0; output.color = moved; output.clip = 1.0; return output; }""", "locations=1 push=0 texel=0 index=1 buffers=1.0u>2,0.2s>10,"),
}


def run(*command):
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    return result.returncode, result.stdout


def compile_all(folder):
    """By file name: the environment, and what is wanted"""
    commands, wanted = [], {}
    for name, (source, expected) in GLSL.items():
        path = os.path.join(folder, name + ".vert")
        with open(path, "w") as file:
            file.write(source)
        # An old module and a new one differ: storage buffers, what the entry point lists
        for environment in ("vulkan1.0", "vulkan1.2") if name not in ("views", "layer") and not name.startswith("address") else ("vulkan1.2",):
            output = f"{name}-{environment}.in.spv"
            commands.append([os.path.join(BIN, "glslang.exe"), "-V", "-g" if environment == "vulkan1.2" else "-g0", "--target-env", environment, "-o", os.path.join(folder, output), path])
            wanted[output] = environment, expected
    for name, (source, expected) in HLSL.items():
        path = os.path.join(folder, name + ".hlsl")
        with open(path, "w") as file:
            file.write(source)
        for environment, *options in (("vulkan1.0",), ("vulkan1.3", "-Od", "-Zi", "-fspv-debug=vulkan-with-source")):
            output = f"{name}-{environment}.in.spv"
            commands.append([os.path.join(BIN, "dxc.exe"), "-nologo", "-spirv", "-fspv-target-env=" + environment, *options, "-T", "vs_6_0", "-E", name, "-Fo", os.path.join(folder, output), path])
            wanted[output] = environment, expected
    return commands, wanted


def break_one(module, code, keep):
    """The first instruction (of the locations for a decoration) without its last words, or with its last id or number changed: a type is of itself, a variable of another class"""
    words = list(struct.unpack(f"<{len(module) // 4}I", module))
    at = 5
    while words[at] & 0xFFFF != code or (code == 71 and words[at + 2] != 30):
        at += words[at] >> 16
    if keep:
        del words[at + keep:at + (words[at] >> 16)]
        words[at] = keep << 16 | code
    elif code == 59:
        words[at + 3] = 6
    else:
        words[at + 2] = words[at + 1]
    return struct.pack(f"<{len(words)}I", *words)


def break_base(module):
    """Its first access chain into a pointer made from a number starts at the number instead"""
    words = list(struct.unpack(f"<{len(module) // 4}I", module))
    at, number, pointer = 5, None, None
    while pointer is None or words[at] & 0xFFFF not in (65, 66) or words[at + 3] != pointer:
        if pointer is None and words[at] & 0xFFFF in (120, 124):
            pointer, number = words[at + 2:at + 4]
        at += words[at] >> 16
    words[at + 3] = number
    return struct.pack(f"<{len(words)}I", *words)


def main(exe, folder, *corpora):
    failures = 0

    def check(name, passed, detail=""):
        nonlocal failures
        failures += not passed
        print(f"  {'ok  ' if passed else 'FAIL'} {name}{'' if passed else f': {detail}'}")

    os.makedirs(folder, exist_ok=True)
    for path in glob.glob(os.path.join(folder, "*.spv")):
        os.remove(path)
    commands, wanted = compile_all(folder)
    with ThreadPoolExecutor(16) as pool:
        for command, (code, output) in zip(commands, pool.map(lambda command: run(*command), commands)):
            if code:
                check(f"{command[-1]} compiles", False, output)
        with open(os.path.join(folder, "uniform-vulkan1.0.in.spv"), "rb") as whole:
            words = whole.read()
        with open(os.path.join(folder, "cut.in.spv"), "wb") as cut:
            cut.write(words[:-8])
        wanted["cut.in.spv"] = "vulkan1.0", "the module is cut short"
        for name, (code, keep, reason) in {"short_matrix": (24, 3, "a broken type"), "short_location": (71, 3, "a broken decoration"), "own_element": (23, None, "a broken type"),
                                           "other_class": (59, None, "a variable without a type")}.items():
            with open(os.path.join(folder, f"{name}.in.spv"), "wb") as broken:
                broken.write(break_one(words, code, keep))
            wanted[f"{name}.in.spv"] = "vulkan1.0", reason
        with open(os.path.join(folder, "address_number-vulkan1.2.in.spv"), "rb") as whole, open(os.path.join(folder, "number_base.in.spv"), "wb") as broken:
            broken.write(break_base(whole.read()))
        wanted["number_base.in.spv"] = "vulkan1.2", "it reads a buffer by an address that isn't one of its push constants"
        broken_names = ("cut.", "short_matrix.", "short_location.", "own_element.", "other_class.", "number_base.")
        # 17 of the 32 attributes leave no place for another set of them
        full = os.path.join(folder, "full.vert")
        with open(full, "w") as file:
            file.write("#version 460\n" + "".join(f"layout(location = {i}) in vec4 a{i};\n" for i in range(17)) + MAIN + " + ".join(f"a{i}" for i in range(17)) + "; }")
        run(os.path.join(BIN, "glslang.exe"), "-V", "-o", os.path.join(folder, "full.in.spv"), full)
        ours = sorted(wanted) + ["full.in.spv"]
        code, output = run(exe, folder, *(os.path.join(folder, name) for name in ours))
        check("the patch runs", code == 0, output)
        lines = {tuple(line.split(" ", 2)[:2]): line.split(" ", 2)[2] for line in output.splitlines()}
        for name, (environment, expected) in sorted(wanted.items()):
            told = [re.sub(r"\+\d+", "", lines.get((name, way), "nothing")) for way in ("same", "vertices")]
            passed = all(line == "ok " + expected for line in told) if expected.startswith("locations") else all(line.startswith("refused " + expected) for line in told)
            check(f"{name[:-7]}: {expected}", passed, told)
        check("full: no place for the previous vertices", lines.get(("full.in.spv", "same"), "").startswith("ok") and "no free vertex attributes" in lines.get(("full.in.spv", "vertices"), ""), lines)
        # The game's outputs keep their locations, and its clip distances are still written
        for name, after in {"uniform-vulkan1.0": "0", "uniform-vulkan1.2": "0", "outputs-vulkan1.0": "4", "outputs-vulkan1.2": "4", "HlslVS-vulkan1.0": "1", "HlslVS-vulkan1.3": "1"}.items():
            check(f"{name}: the positions come after its outputs", lines.get((name + ".in.spv", "kept")) == "ok " + after, lines.get((name + ".in.spv", "kept")))
        check("attributes: no outputs left for the positions", "no free outputs" in lines.get(("attributes-vulkan1.0.in.spv", "kept"), ""), lines.get(("attributes-vulkan1.0.in.spv", "kept")))
        for name in ("outputs-vulkan1.0", "HlslVS-vulkan1.0"):
            text = run(os.path.join(BIN, "spirv-dis.exe"), "--no-color", os.path.join(folder, name + ".in.spv.kept.spv"))[1]
            check(f"{name}: it writes its distances", "BuiltIn ClipDistance" in text, text[:1500])
        check("a declared invariant position stays as it is", "nothing to change" in lines.get(("attributes-vulkan1.0.in.spv", "invariant"), ""), lines)
        check("the mat4 of the previous vertices takes free locations", "+5 " in lines.get(("attributes-vulkan1.0.in.spv", "vertices"), ""), lines)

        # The dumps of games, when they are here: a refusal is an answer, a module that isn't valid none
        found = [path for corpus in corpora for path in glob.glob(os.path.join(corpus, "**", "*.vs*.spv"), recursive=True)]
        dumps = os.path.join(folder, "dumps")
        os.makedirs(dumps, exist_ok=True)
        for path in glob.glob(os.path.join(dumps, "*.spv")):
            os.remove(path)
        batches = [found[i:i + 60] for i in range(0, len(found), 60)]
        refused = [line for _, text in pool.map(lambda batch: run(exe, dumps, *batch), batches) for line in text.splitlines() if " refused " in line and " invariant " not in line]
        made = glob.glob(os.path.join(folder, "*.spv")) + glob.glob(os.path.join(dumps, "*.spv"))

        def validate(path):
            with open(path, "rb") as file:
                minor = file.read(8)[5]
            return path, *run(os.path.join(BIN, "spirv-val.exe"), "--target-env", {0: "vulkan1.0", 3: "vulkan1.1", 5: "vulkan1.2", 6: "vulkan1.3"}[minor], path)

        invalid = [(os.path.basename(path), text) for path, code, text in pool.map(validate, (path for path in made if not path.endswith(".in.spv") and not os.path.basename(path).startswith(broken_names))) if code]
        check(f"{len(made)} modules are valid", not invalid, invalid[:3])
        # Both runs without a difference would give no motion
        text = run(os.path.join(BIN, "spirv-dis.exe"), "--no-color", os.path.join(folder, "skinned-vulkan1.0.in.spv.same.spv"))[1]
        check("the second run reads Luma's set", len(re.findall(r"OpDecorate %\w+ DescriptorSet 3\b", text)) == 3 and "Invariant" in text, text[:2000])
        if found:
            print(f"  {len(found)} dumps, refused: {len(refused)}")
            for line in refused[:5]:
                print("    " + line)
    print(f"  {failures} failures")
    return failures


if __name__ == "__main__":
    sys.exit(1 if main(*sys.argv[1:]) else 0)
