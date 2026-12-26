"""Compiles the shared shader includes to SPIR-V with every function of theirs called, those no shader of Core's calls too. No GPU. Run.py calls it.

Usage: IncludesCheck.py <folder for its files> [includes, like Color/Oklab.hlsl]
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

BIN = os.path.join(os.environ["VULKAN_SDK"], "Bin")
SHADERS = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "Resources", "Global", "Shaders"))
# What Shaders.cpp and LumaCBuffers.cpp define for Vulkan
SPACE = "space7"
DEFINES = {"_D3D11": 0, "_D3D12": 0, "_VULKAN": 1, "LUMA_TEXTURE_SPACE": SPACE, "LUMA_TABLE_TEXTURE_INDEX": f"t112, {SPACE}", "LUMA_SETTINGS_CB_INDEX": f"b13, {SPACE}",
           "LUMA_DATA_CB_INDEX": f"b12, {SPACE}", "LUMA_UI_DATA_CB_INDEX": f"b11, {SPACE}", "LUMA_COMPOSITION_CB_INDEX": f"b10, {SPACE}",
           **{f"LUMA_{name}_SAMPLER_INDEX": f"s{32 + i}, {SPACE}" for i, name in enumerate(("POINT_CLAMP", "LINEAR_CLAMP", "LINEAR_WRAP", "ANISOTROPIC_WRAP", "POINT_WRAP"))}}
ARGUMENTS = ["-nologo", "-HV", "2018", "-I", SHADERS, *(f"-D{name}={value}" for name, value in DEFINES.items())]
SPIRV = ["-spirv", "-O3", "-fspv-target-env=vulkan1.0", "-fvk-b-shift", "48", "0", "-fvk-s-shift", "64", "all", "-fvk-u-shift", "96", "all", "-fspv-use-unknown-image-format"]
SKIPPED = {"Compat/DgVoodoo.hlsl"}  # dgVoodoo gives D3D11
# What an include expects of the shader that includes it: Core's own, or a game's
XEGTAO, SMAA = '#define INPUT_NORMALS 1\n#include "Core/Luma_XeGTAO.hlsl"\n', '#include "Core/Luma_SMAA.hlsl"\n'
BEFORE = {"Effects/FXAA.hlsl": "#define FXAA_PC 1\n#define FXAA_HLSL_5 1\n#define FXAA_QUALITY__PRESET 39\nSamplerState smp;\nTexture2D tex;\n",
          "Effects/LensDistortion.hlsl": "#define ALLOW_LENS_DISTORTION_BLACK_BORDERS 1\n",
          "Effects/XeGTAO.hlsl": XEGTAO, "Effects/GTVBAO.hlsl": XEGTAO, "Effects/XeGTAOTemporal.hlsl": XEGTAO, "Effects/XeGTAO_ViewCenteredSlices.hlsl": XEGTAO,
          "Effects/SMAA.hlsl": SMAA, "Effects/SMAA_Passes.hlsl": SMAA}
VALUES = {"FxaaTex": "{smp, tex}"}  # Of the types that aren't zero
FUNCTION = re.compile(r"^(?:(?:static|inline|precise|noinline|export)\s+)*([\w:]+(?:<[^>]*>)?)\s+(\w+)\s*\((.*)\)\s*(?::\s*\w+\s*)?$", re.DOTALL)
PARAMETER = re.compile(r"^((?:(?:in|out|inout|uniform|const|precise|nointerpolation|noperspective|linear)\s+)*)([\w:]+(?:<[^>]*>)?)\s+(\w+)\s*((?:\[[^\]]*\]\s*)*)", re.DOTALL)
RESOURCE = re.compile(r"^(RW|Rasterizer)?(Texture|Buffer|Structured|ByteAddress|Sampler)")


def run(tool, *arguments):
    return subprocess.run([os.path.join(BIN, tool), *arguments], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="replace")


def split(text):
    """At the commas outside of brackets"""
    parts, depth, start = [], 0, 0
    for i, letter in enumerate(text):
        depth += (letter in "(<[{") - (letter in ")>]}")
        if letter == "," and depth == 0:
            parts.append(text[start:i])
            start = i + 1
    return [part.strip() for part in (*parts, text[start:]) if part.strip() not in ("", "void")]


def find_functions(text, include):
    """The functions the include itself defines, from what the preprocessor made of it: their names with their namespaces, and their parameters"""
    found, scopes, head, own = [], [], "", False
    for line in text.splitlines():
        if marker := re.match(r'\s*#line \d+ "(.*)"', line):
            own = marker[1].replace("\\\\", "/").replace("\\", "/").endswith("Includes/" + include)
            continue
        if line.lstrip().startswith("#"):
            continue
        for part in re.split(r"([{};])", line):
            if part == "{":
                clean = re.sub(r"\[[^\]]*\]\s*(?=\w+[\s<])", "", head).strip() if head.lstrip().startswith("[") else head.strip()
                in_namespaces = all(scope is not None for scope in scopes)
                if name := re.match(r"^namespace\s+(\w+)$", clean):
                    scopes.append(name[1])
                else:
                    if own and in_namespaces and (function := FUNCTION.match(clean)):
                        found.append(("::".join([*scopes, function[2]]), "::".join(scopes), split(function[3]), "numthreads" in head))
                    scopes.append(None)
                head = ""
            elif part == "}":
                if scopes:
                    scopes.pop()
                head = ""
            elif part == ";":
                head = ""
            else:
                head += part + "\n"
    return found


def get_head(include):
    before = BEFORE.get(include, "")
    return before if before == SMAA else f'{before}#include "Includes/Core/Common.hlsl"\n#include "Includes/{include}"\n'


def write_calls(functions, compute):
    """A shader that calls all of them with zeros"""
    lines = []
    for i, (name, scope, parameters, _) in enumerate(functions):
        names, body = [], [f"using namespace {scope};"] if scope else []
        for j, parameter in enumerate(parameters):
            match = PARAMETER.match(parameter)
            if not match:
                raise ValueError(f"{name} has a parameter that can't be read: {parameter}")
            kind, array, value = match[2], match[4].strip(), f"value_{i}_{j}"
            if RESOURCE.match(kind):
                lines.append(f"{kind} {value}{array};")
            else:
                body.append(f"{kind} {value}{array} = {VALUES.get(kind, f'({kind}{array})0')};")
            names.append(value)
        lines.append(f"void call_{i}() {{ {' '.join(body)} {name}({', '.join(names)}); }}")
    lines.append("[numthreads(1, 1, 1)] void main()" if compute else "void main(out float4 target : SV_Target0)")
    return "\n".join([*lines, "{", *(f"   call_{i}();" for i in range(len(functions))), "" if compute else "   target = 0.0;", "}", ""])


def check(folder, include):
    """How many functions it has, and their errors"""
    path = os.path.join(folder, include.replace("/", "_"))
    with open(path, "w", encoding="utf-8") as file:
        file.write(get_head(include))
    preprocessed = run("dxc.exe", *ARGUMENTS, *SPIRV, "-P", path, "-Fi", path + ".i")
    if preprocessed.returncode != 0 or not os.path.exists(path + ".i"):
        return 0, preprocessed.stderr or "it can't be preprocessed"
    with open(path + ".i", encoding="utf-8", errors="replace") as file:
        functions = find_functions(file.read(), include)
    entries = [name for name, _, _, is_entry in functions if is_entry]
    compute = BEFORE.get(include) == XEGTAO
    try:
        calls = write_calls([function for function in functions if not function[3]], compute)
    except ValueError as error:
        return len(functions), str(error)
    with open(path, "a", encoding="utf-8") as file:
        file.write(calls)
    for entry, target in [("main", "cs_6_0" if compute else "ps_6_0"), *((entry, "cs_6_0") for entry in entries)]:
        output = f"{path}.{entry}.spv"
        compiled = run("dxc.exe", *ARGUMENTS, *SPIRV, "-T", target, "-E", entry, path, "-Fo", output)
        if compiled.returncode != 0:
            return len(functions), compiled.stderr
        validated = run("spirv-val.exe", "--target-env", "vulkan1.0", output)
        if validated.returncode != 0:
            return len(functions), validated.stdout + validated.stderr
    return len(functions), ""


def main(folder, includes=()):
    os.makedirs(folder, exist_ok=True)
    root = os.path.join(SHADERS, "Includes")
    every = [os.path.relpath(os.path.join(path, name), root).replace("\\", "/") for path, _, names in os.walk(root) for name in names if name.endswith(".hlsl")]
    names = list(includes) or sorted(set(every) - SKIPPED)
    failures = 0
    with ThreadPoolExecutor() as pool:
        for name, (count, error) in zip(names, pool.map(lambda name: check(folder, name), names)):
            failures += bool(error)
            print(f"  {'FAIL' if error else 'ok  '} {name}: {count} functions" + (("\n" + error[:3000]) if error else ""))
    return failures


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2:]))
