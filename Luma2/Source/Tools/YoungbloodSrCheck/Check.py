"""Wolfenstein: Youngblood: the C++ side of its Render Scale and of frame generation's camera, on the CPU. No game and no GPU.

    python Check.py [--game <Youngblood_x64vk.exe>] [--shaders <folder of its SPIR-V, "<hash>.<stage>.spv">]

ScaleCheck.cpp: the sizes, the jitter's phases, the engine's variables and what runs in the place of its calls. --game also looks for the engine's
code in the executable. CameraCheck.cpp: the camera's matrices against the shader's motion vectors. ShaderCheck.cpp, with --shaders:
the game's pixel shaders that Render Scale and Ray Reconstruction change, through the Vulkan SDK's validator. GuideCheck.py, with --shaders: Ray
Reconstruction's shaders and the blur of the reflections. RayCheck.py, with --shaders: the rays' random numbers and the glass. Needs Visual Studio."""
import argparse
import concurrent.futures
import functools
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
    """The ray tracing shaders decompiled before and after RayJitterPatch.hpp and RayHitPatch.hpp: what isn't as it should be"""
    @functools.cache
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

    def read_marks(text):
        """The code with "MARK<bit>" for each test of the blur's radius, and whether a radius has a bit"""
        limits = set()
        for value, steps, bits in re.findall(r"float (\w+) = fract\(\w+\._m19\.y\) \* 4096\.0;\nuint (\w+) = (uint\(\1 \+ 0\.5\));\n", text):
            text = re.sub(rf"float {value} = .*\nuint {steps} = .*\n", "", text)
            test = rf"\(\(abs\({value} - float\({steps}\)\) < {number}\) && \({steps} < (\d+)u\)\) && \(\({steps} & (\d+)u\) != 0u\)"
            limits.update((float(tolerance), int(end)) for tolerance, end, _ in re.findall(test, text))
            text = re.sub(test, r"MARK\3", text)

        def is_on(radius, change):
            tolerance, end = next(iter(limits))
            steps = f32(radius) % 1 * 4096
            return abs(steps - int(steps + 0.5)) < tolerance and int(steps + 0.5) < end and bool(int(steps + 0.5) & change)
        return text, is_on if len(limits) == 1 else None

    # RayHitPatch.hpp's: the game's lines and those in their place, with the names numbered as they come. The same for all 8 shaders.
    hits = {
        "lights": ("""bool a = (b._m16.w == 0.0) || (c == 0u);
uint d = e;
uint f = g & 4095u;
h._m1 = i(j);
if (((b._m40 >> uint(4)) & 3u) != k)""", """bool a = b._m16.w == 0.0;
bool c = d == 0u;
bool e = a || c;
bool f = (MARK4) && (!((a && (0.0 < b._m16.z)) || c));
g = f ? min(d, 1024u) : g;
uint h = f ? 0u : i;
uint j = f ? h : (k & 4095u);
uint l = m(n);
o._m1 = l;
if ((((b._m40 >> uint(4)) & 3u) != p) || (f && ((l & 3u) == 3u)))"""),
        "view": ("vec3 a = normalize(b._m1.xyz - c);", "vec3 a = mix(normalize(b._m1.xyz - c), -gl_WorldRayDirectionNV, vec3(float(MARK32)));"),
        "ambient": ("""a += max(b * c(d), vec3(0.0));
e._m20 += ((a * f) / vec3(3.1400001049041748046875));""", """float a = b(c);
d += max(e * a, vec3(0.0));
bool f = MARK8;
float g = 1.0 - (clamp(abs(h._m3), 0.0, 1.0) * 0.800000011920928955078125);
float i = g * g;
float j = i * i;
float k = 1.0 - j;
vec3 l = mix(h._m6, gl_WorldRayDirectionNV + (h._m6 * (min(dot(gl_WorldRayDirectionNV, h._m6), 0.0) * (-2.0))), vec3(f ? (k * (sqrt(k) + j)) : 0.0));
vec3 m = l * (f ? inversesqrt(dot(l, l)) : 1.0);
h._m20 += ((max((((n - (o * m.y)) + (p * m.z)) - (q * m.x)) * a, vec3(0.0)) * r) / vec3(3.1400001049041748046875));"""),
    }

    def rename(text):
        names = {}
        return re.sub(r"\b_\d+\b", lambda name: names.setdefault(name[0], chr(ord("a") + len(names))), text)

    def compare(name, stage, kind):
        before, after = decompile(os.path.join(shaders, f"{name}.{stage}.spv")), decompile(os.path.join(patched, f"{name}.{kind}.spv"))
        return [line for line in before if line not in after], "\n".join(line for line in after if line not in before)

    hit_shaders, ray_shaders = ("2FF1586E", "54D9F761", "5E2C1568", "6614C4E8", "73085A05", "7E0B569C", "86B9A3AF", "D7BA0AB7"), ("A36503BF", "AFCFDDD3")
    with concurrent.futures.ThreadPoolExecutor(4) as pool:  # All of them next to each other first
        files = [os.path.join(shaders, f"{name}.{stage}.spv") for names, stage in ((hit_shaders, 5316), (ray_shaders, 5313)) for name in names]
        files += [os.path.join(patched, f"{name}.{kind}.spv") for names, kinds in ((hit_shaders, (*hits, "release", "hits", "hits-reverse")), (ray_shaders, ("jitter", "offset", "rays", "reverse"))) for name in names for kind in kinds]
        list(pool.map(decompile, files))
    wrong = []
    for name in hit_shaders:
        parts = {}
        for kind, (game, ours) in hits.items():
            removed, added = compare(name, 5316, kind)
            text, is_on = read_marks(added)
            if rename("\n".join(removed)) != game or rename(text) != ours:
                wrong.append(f"{name}.{kind}: another change than the patch's: {rename(text)}")
            bit = int(re.search(r"MARK(\d+)", ours)[1])
            if not is_on or any(is_on(player + change / 4096, bit) != bool(change & bit) for player in (0, 2, 50, 300) for change in range(256)) or any(is_on(radius, bit) for radius in (50.1, 7.3, 0.5, 2.25, 33.3, 2.04, 50.04, 50.001, 50.002, 50.042, *(50 + change / 4096 for change in range(256, 4096)))):
                wrong.append(f"{name}.{kind}: its mark")
            parts[kind] = [rename(line) for line in text.splitlines()]
        for kind, changes in (("release", ("view", "ambient")), ("hits", tuple(hits)), ("hits-reverse", tuple(hits))):
            if sorted(rename(line) for line in read_marks(compare(name, 5316, kind)[1])[0].splitlines()) != sorted(sum((parts[change] for change in changes), [])):
                wrong.append(f"{name}.{kind}: more than its {len(changes)} changes")
    for name in ray_shaders:
        for kind in ("jitter", "offset", "rays", "reverse") + (("lobe", "all") if name == "A36503BF" else ()):  # The third and the fourth are both, in either order
            removed, added = compare(name, 5313, kind)
            title = f"{name}.{kind}"
            text, is_on = read_marks(added)
            added = text.splitlines()
            has_lobe = kind in ("lobe", "all")
            has_jitter, has_offset = kind not in ("offset", "lobe"), kind not in ("jitter", "lobe")
            if (len(added), len(removed)) != (7 * has_jitter + 2 * has_offset + has_lobe, 2 * has_jitter + has_offset + has_lobe) or not is_on:
                wrong.append(f"{title}: {len(added)} lines for {len(removed)} of the game's")
                continue
            jitter = re.search(r"int (\w+) = int\(\w+\._m6\.x\);\nfloat (\w+) = \(\(\1 & 1\) == 0\) \? 0\.25 : \(-0\.25\);\nfloat (\w+) = \2 \* .*;\n"
                               r"bool (\w+) = MARK1;\nint (\w+) = \1 & 31;\nvec2 \w+ = \(vec2\(gl_LaunchIDNV\.xy\) \+ vec2\(0\.5\)\) \+ vec2\(\4 \? (\w+)\[\5\]\.x : \3, \4 \? \6\[\5\]\.y : \3\);", text)
            offset = re.search(rf"bool (\w+) = MARK2;\n.*\(\(\1 \? {number} : {number}\) \+ \(\(\1 \? {number} : {number}\) \* ", text)
            lobe = re.search(rf"float \w+ = \(MARK16\) \? {number} : 0\.75;", text)
            if bool(jitter) != has_jitter or bool(offset) != has_offset or bool(lobe) != has_lobe or (lobe and abs(float(lobe[1]) - 0.95) > 1e-6):
                wrong.append(f"{title}: another change than the patch's")
                continue
            if jitter:
                table = next(line for line in added if f" {jitter[6]}[32] = " in line)
                if any(not near(map(float, got), wanted) for got, wanted in zip(re.findall(rf"vec2\({number}, {number}\)", table), expected, strict=True)):
                    wrong.append(f"{title}: the table isn't the jitter's")
            if offset:
                line = next(line for line in added if f"({offset[1]} ? " in line)
                ours = f"(({offset[1]} ? {offset[2]} : {offset[3]}) + (({offset[1]} ? {offset[4]} : {offset[5]}) * "
                if line.replace(ours, f"({offset[3]} + ({offset[5]} * ") not in removed or not near(map(float, offset.group(2, 3, 4, 5)), (0.001, 0.005, 0.0015, 0.007)):
                    wrong.append(f"{title}: more than the offset's numbers changed")
            for player in (0, 2, 50, 300):
                if any(is_on(player + change / 4096, bit) != bool(change & bit) for change in range(256) for bit in (1, 2, 16)):
                    wrong.append(f"{title}: the marks at a radius of {player}")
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
            with concurrent.futures.ThreadPoolExecutor(5) as pool:
                traced = pool.submit(subprocess.run, [sys.executable, os.path.join(HERE, "RayCheck.py"), os.path.abspath(arguments.shaders), patched], capture_output=True, text=True)
                results = list(pool.map(lambda file: subprocess.run([validator, "--target-env", "vulkan1.1", file], capture_output=True, text=True), files))
                rays = check_rays(arguments.shaders, patched)
            broken = [f"{os.path.basename(file)}: {result.stderr.strip()[:200]}" for file, result in zip(files, results) if result.returncode]
            print(f"{'FAIL' if broken or not files else 'ok  '} the {len(files)} changed shaders are valid", *broken[:3], sep="\n     " if broken else "")
            total += bool(broken) or not files
            print(f"{'FAIL' if rays else 'ok  '} the rays: the game's own without a mark, else against the jitter of the frame's phase, from nearer to the surface, in a wider lobe, and what they hit in other light", *rays, sep="\n     " if rays else "")
            total += bool(rays)
            traced = traced.result()
            print(traced.stdout + traced.stderr, end="")
            total += traced.returncode
            guides = guides.result()
            print(guides.stdout + guides.stderr, end="")
            total += guides.returncode
    print(f"{total} failed")
    sys.exit(total != 0)
